template<variants V>
void *core<V>::native_copied_continuation(decoded_block &owner, u32 cell, bool code_write) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
#if defined(__aarch64__) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st || !st->tiered_compilation || !owner.valid ||
            !owner.native_family || !owner.instruction_slot(cell))
            return nullptr;
        auto *family = static_cast<typename J::native_family *>(owner.native_family);
        if (family->compiled_linear != owner.start_linear) return nullptr;
        auto *slot = static_cast<typename J::native_block *>(native_rebind_precision(owner, false));
        if (!slot) return nullptr;
        typename J::native_block *copied = nullptr;
        const u8 memory = slot->checked_memory ? 2 : slot->checked_write ? 1 : 0;
        if (code_write) {
            const u32 key = cell | static_cast<u32>(slot->fp_variant) << 16 |
                            static_cast<u32>(memory) << 24;
            const auto found = family->code_write_continuation.find(key);
            if (found != family->code_write_continuation.end()) {
                copied = found->second;
            } else {
                auto *built = static_cast<typename J::native_block *>(
                    native_build_copied(owner, slot, UINT32_MAX, cell));
                if (built) {
                    family->retired_artifacts.emplace_back(built);
                    st->copied_continuation_builds++;
                }
                family->code_write_continuation.emplace(key, built);
                copied = built;
            }
        } else {
            if (slot->copied_baseline && slot->state == 1) copied = slot;
            else if (slot->upgrade_from && slot->upgrade_from->copied_baseline &&
                     slot->upgrade_from->state == 1)
                copied = slot->upgrade_from;
            auto *&spare = family->copied_continuation[slot->fp_variant][memory];
            if (!copied && !spare &&
                !family->copied_continuation_attempted[slot->fp_variant][memory]) {
                family->copied_continuation_attempted[slot->fp_variant][memory] = true;
                if (auto *built = static_cast<typename J::native_block *>(
                        native_build_copied(owner, slot, UINT32_MAX))) {
                    family->retired_artifacts.emplace_back(built);
                    spare = built;
                    st->copied_continuation_builds++;
                }
            }
            if (!copied) copied = spare;
        }
        if (!copied || copied->state != 1 || !copied->baseline_publication ||
            (native_state_mask & copied->baseline_required_mask))
            return nullptr;
        void *target = nullptr;
        size_t index = cell;
        if (!copied->region) {
            target = copied->baseline_publication->entry(cell);
        } else {
            const auto &sites = copied->region->sites;
            const auto site = std::lower_bound(sites.begin(), sites.end(), cell,
                [](const auto &candidate, u32 value) { return candidate.ci_cell < value; });
            if (site == sites.end() || site->ci_cell != cell) return nullptr;
            index = static_cast<size_t>(site - sites.begin());
            target = copied->baseline_publication->entry(index);
        }
        if (!target) return nullptr;
        // x87 and SSE: no #NM; SSE: OSFXSR.
        if (index < copied->landing_checks.size()) {
            using L = typename J::baseline_template_library;
            const u8 takes = copied->landing_checks[index];
            if (takes & L::LANDS_HOST_NZCV) return nullptr;
            if ((takes & L::SIMD_PROVES_GUARD) &&
                ((regs.CR0 & 0x0Cu) || !(regs.CR4 & (1u << 9))))
                return nullptr;
            if ((takes & L::SIMD_PROVES_ROUNDING) && !fpu.apply_sse_rounding(mxcsr >> 13))
                return nullptr;
            if ((takes & L::X87_PROVES_GUARD) && (regs.CR0 & 0x0Cu)) return nullptr;
        }
        auto *&landing = copied->region ? st->region_continuation : st->copied_landing;
        if (!landing) {
            // mov x8,x20; movz/movk x9; add x9,x19,x9; ldr x9,[x9]; br x9.
            const auto &L = st->layout;
            const auto byte_field = [](i64 offset) { return offset >= 0 && offset < 4096; };
            if (!byte_field(L.ftag) || !byte_field(L.fmmx_raw_mask) || !byte_field(L.fwide) ||
                !byte_field(L.ftop) || (L.fsw & 1) || !byte_field(L.fsw / 2))
                return nullptr;
            const auto at = [](i64 offset) { return static_cast<u32>(offset) << 10; };
            const u64 field = static_cast<u64>(
                reinterpret_cast<uintptr_t>(&native_landing_target) -
                reinterpret_cast<uintptr_t>(this));
            std::vector<u32> code;
            if (copied->region) {
                code.push_back(0xaa1403e8u);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                code.push_back(0xaa1f03eeu); // mov x14,xzr
#endif
            }
            code.insert(code.end(), {
                0x9100026au | at(L.ftag), // add x10,x19,#tag
                0xf940014au, 0x8a4a054au, 0x9200c14au, 0xaa4a1d4au, 0x9200854au, 0xaa4a394au,
                0x92000d4au, 0xaa4a714au, 0x92401d5cu,
                0x3940026au | at(L.fmmx_raw_mask), // ldrb w10,[x19,#mmx_raw_mask]
                0x3940026bu | at(L.fwide), // ldrb w11,[x19,#wide]
                0xaa0a439cu, 0xaa0b239cu,
                0x3940026au | at(L.ftop), // ldrb w10,[x19,#top]
                0x7940026bu | at(L.fsw / 2), // ldrh w11,[x19,#sw]
                0xb368095cu, 0xaa0b839cu,
                0xd2800009u | ((static_cast<u32>(field) & 0xffffu) << 5),
                0xf2a00009u | ((static_cast<u32>(field >> 16) & 0xffffu) << 5),
                0x8b090269u, 0xf9400129u, 0xd61f0120u});
            landing = _MIR_publish_thunk(
                st->ctx, reinterpret_cast<const u8 *>(code.data()), code.size() * sizeof(u32));
            if (!landing) return nullptr;
        }
        native_landing_target = target;
        st->copied_continuations++;
        return landing;
#else
        return nullptr;
#endif
    }
    return nullptr;
}

template<variants V>
void core<V>::native_deferred_fetch(decoded_cell &cell, u32 prefix, u32 guest_eip,
                                    decoded_block *owner, u32 index) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        native_continuation_target = nullptr;
        if (!st || !owner || !owner->valid || owner->region_data() ||
            index >= owner->instruction_count ||
            owner->cells[index].pc_offset != cell.pc_offset ||
            owner->start_linear + cell.pc_offset != segd[SEG_CS].base + guest_eip) {
            fprintf(stderr, "[x86] fatal: deferred-fetch arm lost its owner at %04x:%08x\n",
                    regs.CS, guest_eip);
            abort();
        }
        st->deferred_fetch_arms++;
        prepare_direct_ci_exception(cell);
        regs.EIP = guest_eip;
        start_regs.EIP = guest_eip;
        d.start_IP = guest_eip;
        d.cyc = 0;
        d.fetched = 0;
        d.rep = 0;
        native_settle_prefix = prefix;
        decoded_cell &live = owner->cells[index];
        if (live.exec == &core::cached_deferred_fetch) {
            materialize_deferred_fetch(*owner, live);
        } else {
            const bool cs32 = traits::isa386 && segd[SEG_CS].db;
            span_chk(SEG_CS, guest_eip, live.length);
            const u32 first = segd[SEG_CS].base + guest_eip;
            const u32 last = segd[SEG_CS].base +
                (cs32 ? guest_eip + live.length - 1
                      : static_cast<u16>(guest_eip + live.length - 1));
            (void)translate_fetch(first);
            if ((last ^ first) >> 12) (void)translate_fetch(last);
        }
        executing_cell = nullptr;
        regs.EIP = owner->start_linear - segd[SEG_CS].base;
        void *target = native_copied_continuation(*owner, index);
        if (!target) {
            auto *family = static_cast<typename J::native_family *>(owner->native_family);
            fprintf(stderr,
                    "[x86] fatal: no copied body continues the completed owner %04x:%08x at "
                    "cell %u (%s)\n", regs.CS, regs.EIP, index,
                    !family ? "no family" : st->baseline_last_error.c_str());
            abort();
        }
        st->deferred_continuations++;
        native_continuation_target = target;
    } else {
    }
}

template<variants V>
u32 core<V>::native_exec_cell(decoded_cell *cell, u32 index, bool para) {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) {
        return 1;
    } else {
        const bool para_terminal = para && (index & 0x8000'0000u);
        index &= 0x7FFF'FFFFu;
        if (dynamic_poll_target) [[unlikely]] dynamic_poll_native();
        if (para && code_write_census) [[unlikely]] note_helper_census(*cell);
        const u64 para_mask = native_state_mask;
        const u32 para_next = regs.EIP + cell->length;
        bool para_sync = para && decoded_cell_may_set_synchronous_exit(
            *cell, (cell->immediate0 & decoded_native_hypercall_interior) != 0);
        const bool para_state_terminal = para_terminal && decoded_cell_para_state_terminal(*cell);
        native_checked_write_self_invalidated = false;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (count_ctrans) [[unlikely]] note_ctrans(cell->opcode, cell->opcode2, false);
#endif

        instruction_context context{};
#if defined(PC_CI_RUNTIME_PROFILES)
        if (flag_profile) [[unlikely]] flag_profile->begin_instruction();
#endif

        context.clear_rf_after = rf_pending_clear;
        rf_pending_clear = false;
        clear_access_cpl();
        clear_cached_instruction_transients();
        d.start_IP = regs.EIP;
        native_settle_dynamic = 0;
        start_regs = regs;
        restart_eip_only = false;
        load_cached_cell(*cell);
        const bool chain_was = cached_chain_active;
        const bool raw_was = cached_chain_host_mmu;
        cached_chain_active = false;
        cached_chain_host_mmu = false;
        execute_decoded_cell_once(*cell);
        cached_chain_active = chain_was;
        cached_chain_host_mmu = raw_was;

        u32 consumed;
        if (d.gp_after || segd[SEG_CS].limit != 0xFFFF'FFFFu) [[unlikely]] {
            consumed = finish_instruction(context, cell);
        } else {
            if (context.clear_rf_after && !rf_pending_clear) regs.F.RF = 0;
            const bool dynamic_rep = d.rep && d.string_op;
            if (!dynamic_rep) d.cyc = cell->modeled_cycles;
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
            note_ci_profile_retire(cell->opcode, cell->opcode2);
#endif

            clear_access_cpl();
            consumed = dynamic_rep ? instruction_ticks(d.cyc) : d.cyc;
            cycles += consumed;
            // A port access: an IRQ its device made deliverable is taken before the next
            // instruction. WRMSR: it serializes.
            const bool port_cell = (cell->opcode >= 0xE4 && cell->opcode <= 0xE7) ||
                                   (cell->opcode >= 0xEC && cell->opcode <= 0xEF) ||
                                   (cell->opcode >= 0x6C && cell->opcode <= 0x6F);
            const bool wrmsr_cell = cell->opcode == 0x0F && cell->opcode2 == 0x30;
            virtual_end() = d.rep_budget_end ||
                            ((para || port_cell || wrmsr_cell) && virtual_end());
        }

        // POPF
        if (para_sync && para_state_terminal && cell->opcode == 0x9D)
            para_sync = interrupt_inhibit || regs.F.TF || halted;
        if (para && (para_sync ||
                     (native_state_mask != para_mask && !para_state_terminal) ||
                     regs.EIP != para_next || native_checked_write_self_invalidated)) {
            native_checked_write_self_invalidated = false;
            virtual_end() = true;
        }
        if (native_checked_write_self_invalidated) [[unlikely]] {
            native_checked_write_self_invalidated = false;
            virtual_end() = true;
            native_burst_prev = nullptr;
            native_burst_ci = nullptr;
        }
        if (virtual_end()) {
            *cached_chain_master_cycles += settle_virtual_block_escape(consumed, true);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            cached_chain_retired += index + 1;
#endif
            executing_cell = nullptr;
            return 1;
        }
        if (d.rep && d.string_op && consumed > cell->modeled_cycles)
            *cached_chain_master_cycles += consumed - cell->modeled_cycles;
        executing_cell = nullptr;
        clear_access_cpl();
        clear_cached_instruction_transients();
        return 0;
    }
}
