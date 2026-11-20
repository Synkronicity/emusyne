
template<variants V>
typename core<V>::native_debug_counts core<V>::native_debug() const {
    native_debug_counts c{};
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        if (auto *st = static_cast<typename J::state *>(native_state)) {
            c.submitted = st->submitted.load(std::memory_order_relaxed);
            c.completed = st->completed.load(std::memory_order_relaxed);
            c.adopted = st->adopted.load(std::memory_order_relaxed);
            c.compiles = st->compiles.load(std::memory_order_relaxed);
            c.para_compiles = st->para_compiles.load(std::memory_order_relaxed);
            c.para_entries = st->para_entries;
            c.para_cells = st->para_cells;
            c.entries_native = st->entries_native;
            c.entries_ci = st->entries_ci;
            c.baseline_compiles = st->baseline_compiles;
            c.baseline_rejects = st->baseline_rejects;
            c.baseline_publish_failures = st->baseline_publish_failures;
            c.baseline_last_error = st->baseline_last_error;
            c.resolver_yield_exits = st->bs_side + st->bs_deadline;
            c.indexed_ci_resumes = st->indexed_ci_resumes;
            c.copied_continuations = st->copied_continuations;
            c.guard_copied_resumes = st->guard_copied_resumes;
            c.fpu_demotions = st->fpu_demotions;
            c.guard_rebound_resumes = st->guard_rebound_resumes;
            c.guard_sibling_jumps = st->guard_sibling_jumps;
            c.copied_continuation_builds = st->copied_continuation_builds;
            c.deferred_fetch_arms = st->deferred_fetch_arms;
            c.deferred_continuations = st->deferred_continuations;
            c.x87_exact_arms = st->x87_exact_arms;
            c.simd_exact_calls = st->simd_exact_calls;
            c.baseline_cold_islands = st->baseline_cold_islands;
            c.indexed_ci_resume_misses = st->indexed_ci_resume_misses;
            c.p6simd_cells = st->p6simd_cells.load(std::memory_order_relaxed);
            c.v128_cells = st->v128_cells.load(std::memory_order_relaxed);
            c.sse_runs = st->sse_runs.load(std::memory_order_relaxed);
            c.sse_run_cells = st->sse_run_cells.load(std::memory_order_relaxed);
            c.sse_run_fallbacks = st->sse_run_fallbacks;
            c.sse_exact_promotions = st->sse_exact_promotions;
            c.sse_cold_exits = st->sse_cold_exits;
            c.checked_memory_promotions = st->checked_memory_promotions;
            c.raw_write_promotions = st->raw_write_promotions;
            c.checked_demotions = st->checked_demotions;
            c.checked_repromotions = st->checked_repromotions;
            c.p6_helper_cells = st->p6_helper_cells.load(std::memory_order_relaxed);
            c.para_helper_cells = st->para_helper_cells.load(std::memory_order_relaxed);
            c.x87inline_cells = st->x87inline_cells.load(std::memory_order_relaxed);
            c.ccall_cells = st->ccall_cells.load(std::memory_order_relaxed);
            c.x87_wide_compiles = st->x87_wide_compiles.load(std::memory_order_relaxed);
#ifdef PC_CI_NATIVE_CCALL_PROFILE
            c.helper_profile_available = true;
            c.boundary_calls = st->ccall_helper[J::CPH_BURST];
            c.service_calls = st->ccall_helper[J::CPH_HYPERCALL];
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
            for (u32 n = 0; n < 6; n++) c.div[n] = st->sc_div[n] + div_census_ci[n];
#endif
        }
    }
    return c;
}

template<variants V>
u64 core<V>::native_entry_layout_errors() const {
    u64 errors = 0;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *st = static_cast<const typename J::state *>(native_state);
        if (!st) return 0;
        for (const auto &family_slot : st->cache) {
            const auto *family = family_slot.second.get();
            if (!family) continue;
            for (const auto &precision_slots : family->artifact)
                for (const auto &artifact_slot : precision_slots) {
                    const auto *nb = artifact_slot.get();
                    if (!nb || nb->state != 1) continue;
                    const void *expected_entry = nb->machine_code;
#if X86_JIT_X64_PIN
                    if (nb->x64_flags_entry) expected_entry = nb->x64_flags_entry;
#endif
                    if (!nb->entry || nb->entry != expected_entry) { ++errors; continue; }
                    typename J::host_dispatch_prefix prefix;
                    memcpy(&prefix, static_cast<const u8 *>(nb->entry) - sizeof(prefix), sizeof(prefix));
                    errors += prefix.owner != __atomic_load_n(
                        &nb->host_dispatch_owner_cell.owner, __ATOMIC_ACQUIRE);
                    errors += prefix.ci != &core::cached_block_native_prefix_entry;
                }
        }
    }
#endif
    return errors;
}

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
template<variants V>
void core<V>::native_trace_prev_artifact(FILE *file) const {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        const auto *nb = static_cast<const typename J::native_block *>(native_burst_prev);
        if (!nb) {
            fputs(" nart=none", file);
            return;
        }
        fprintf(file, " nart=%08x nphys=%08x nic=%u ncells=",
                nb->dbg_eip, nb->key.physical_start, nb->icount);
        for (u32 n = 0; n < nb->icount; n++) {
            const auto &cell = nb->cells[n];
            fprintf(file, "%02x%02x%02x%02x",
                    cell.opcode, cell.opcode2, cell.modrm, cell.rep);
            if (n + 1 != nb->icount) fputc(',', file);
        }
    }
}

#endif

template<variants V>
typename core<V>::native_compile_counts core<V>::native_compile_debug() const {
    native_compile_counts c{};
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        if (auto *st = static_cast<typename J::state *>(native_state)) {
            c.async = st->async;
            c.compile_ns_total = st->compile_ns_total.load(std::memory_order_relaxed);
            c.compiles = st->compiles.load(std::memory_order_relaxed);
            c.baseline_attempts = st->baseline_attempts;
            c.baseline_attempt_ns = st->baseline_attempt_ns;
            c.baseline_compiles = st->baseline_compiles;
            c.baseline_rejects = st->baseline_rejects;
            c.baseline_publish_failures = st->baseline_publish_failures;
            c.quick_compiles = st->quick_compiles.load(std::memory_order_relaxed);
            c.quick_compile_ns = st->quick_compile_ns.load(std::memory_order_relaxed);
            c.upgrade_compiles = st->upgrade_compiles.load(std::memory_order_relaxed);
            c.upgrade_compile_ns = st->upgrade_compile_ns.load(std::memory_order_relaxed);
            c.upgrades_adopted = st->upgrades_adopted;
            c.upgrades_discarded = st->upgrades_discarded;
            c.upgrade_ring_pushes = st->upgrade_ring ? st->upgrade_ring->pushes : 0;
            c.baseline_cs_pinned = st->baseline_cs_pinned;
            c.mir_cs_pinned = st->mir_cs_pinned;
            c.baseline_sse_twins = st->baseline_sse_twins;
            c.baseline_host_conditions = st->baseline_host_conditions;
            c.gameplay_compile_valid = st->gameplay_compile_base_valid;
            if (c.gameplay_compile_valid) {
                c.gameplay_compile_ns = c.compile_ns_total - st->gameplay_compile_ns_base;
                c.gameplay_compiles = c.compiles - st->gameplay_compiles_base;
                c.gameplay_baseline_attempts =
                    c.baseline_attempts - st->gameplay_baseline_attempts_base;
                c.gameplay_baseline_attempt_ns =
                    c.baseline_attempt_ns - st->gameplay_baseline_attempt_ns_base;
                c.gameplay_baseline_compiles =
                    c.baseline_compiles - st->gameplay_baseline_compiles_base;
                c.gameplay_baseline_rejects =
                    c.baseline_rejects - st->gameplay_baseline_rejects_base;
                c.gameplay_baseline_publish_failures = c.baseline_publish_failures -
                    st->gameplay_baseline_publish_failures_base;
            }
        }
    }
    return c;
}

template<variants V>
native_policy_snapshot core<V>::native_policy_debug() const {
    native_policy_snapshot out{};
    using J = x86_native_jit<V>;
    const auto *st = static_cast<const typename J::state *>(native_state);
    auto add = [&](const char *name, const std::string &value) {
        out.text += "  ";
        out.text += name;
        out.text += " = ";
        out.text += value;
        out.text += '\n';
    };
    auto yesno = [](bool value) { return value ? "on" : "off"; };

    add("cpu generation", traits::isa_sse ? "p3/sse" : traits::isa_mmx ? "p2/mmx" :
                          traits::timing_p5                                        ? "p5" : traits::timing_p6                                        ? "p6-timing" : "legacy");
    add("native tier", st ? "enabled" : "disabled");
    add("shared block budget", "instructions=" + std::to_string(cached_decode_instruction_limit) +
        ", source-pages=" + std::to_string(cached_decode_source_limit));
    add("shared CFG", cached_decode_cycle_limit && cached_decode_cfg_enabled
        ? "on; up to 64 basic blocks; forward direct edges; backedge/cycle-budget checkpoints"
        : "off; shared linear owners");
    add("shared block duration", cached_decode_cycle_limit
        ? "target-hz=" + std::to_string(cached_decode_clock_hz) +
          ", divisor=" + std::to_string(cached_decode_cycle_divisor) +
          ", modeled-cycle-limit=" + std::to_string(cached_decode_cycle_limit) +
          ", rounding=floor (minimum 1); indivisible-instruction/shadow exceptions; REP runtime deadline"
        : "off");
    const char *stop_names[] = {"natural", "instructions", "cycles", "source-pages", "deferred"};
    std::string decode_stops;
    for (size_t n = 0; n < cached_decode_stops.size(); ++n) {
        if (n) decode_stops += ", ";
        decode_stops += std::string(stop_names[n]) + "=" + std::to_string(cached_decode_stops[n]);
    }
    add("shared decode stops (builds, not executions)", decode_stops);
#if defined(__aarch64__)
    add("native block ABI", "preserve-none GPR/SIMD; host preservation once per chain");
#endif
    const char *configured_precision = fpu.native_precision == X87::core::NATIVE_FP32 ? "fp32" :
                                       fpu.native_precision == X87::core::NATIVE_FP64 ? "fp64" :
                                                                                       "mixed";
    add("x87 precision policy", fpu.mode == X87::core::DIRECT_HARDWARE ?
        "hardware x87 control word" : configured_precision);
    add("effective x87 mode", std::to_string(fpu.mode));
    add("x87 mode name", fpu.mode == X87::core::DIRECT_HARDWARE ? "Direct hardware" :
        fpu.mode == X87::core::HOST_DOUBLE ? "Host double precision" :
        fpu.mode == X87::core::GUARDED_HOST                                                                        ? "Guarded host" : "Exact SoftFloat");
#if X86_JIT_X64_PIN
    add("hardware x87 bank", yesno(st && st->x64_host_x87 && fpu.mode != X87::core::HOST_DOUBLE));
#endif
    add("x87 note publication",
        x87_note_publication == X87::core::NOTE_NONE ? "none" : "packed");
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    add("kernel HOT view experiment", yesno(native_host_dispatch_kernel_hot));
    for (u8 bank = 0; bank < native_host_dispatch_seen_keys; ++bank) {
        char value[96];
        snprintf(value, sizeof value, "bank=%u mode=%02x stable-key=%016llx",
            static_cast<u32>(bank), static_cast<u32>(native_host_dispatch_seen_mode[bank]),
            static_cast<unsigned long long>(native_host_dispatch_seen_key[bank]));
        add("qualified HOT view", value);
    }
#endif
    if (st) {
        add("compile pipeline", std::string(st->async ? "async" : "synchronous") +
            ", tiered=" + yesno(st->tiered_compilation) +
            ", threshold=" + std::to_string(st->threshold) +
            ", speculative=" + yesno(st->spec) +
            ", cold-floor=" + std::to_string(st->cold_floor) +
            ", cold-limit=" + std::to_string(st->cold_limit));
        add("copy-and-patch baseline",
            "threshold=" + std::to_string(st->baseline_threshold) +
            ", installed=" + std::to_string(st->baseline_compiles) +
            ", unsupported=" + std::to_string(st->baseline_rejects) +
            ", publication-failures=" + std::to_string(st->baseline_publish_failures));
        if (st->tiered_compilation)
            add("optimized upgrades",
                "offered-by-count=" + std::to_string(st->upgrade_ring_drained) +
                (st->upgrade_ring_lost
                     ? " (" + std::to_string(st->upgrade_ring_lost) + " recovered after ring overflow)"
                     : std::string{}) +
                ", candidates=" + std::to_string(st->upgrade_candidates.size()) +
                ", waiting=" + std::to_string(st->upgrade_waiting.size()) +
                ", adopted=" + std::to_string(st->upgrades_adopted) +
                ", discarded=" + std::to_string(st->upgrades_discarded));
        const auto unsupported_summary = [](const auto &counts, const auto &base,
                                             bool subtract_base) {
            std::vector<std::pair<u64, u16>> ranked;
            u64 total = 0;
            for (u16 opcode = 0; opcode < counts.size(); ++opcode) {
                const u64 value = counts[opcode] - (subtract_base ? base[opcode] : 0);
                total += value;
                if (value) ranked.emplace_back(value, opcode);
            }
            std::sort(ranked.begin(), ranked.end(), [](const auto &lhs, const auto &rhs) {
                return lhs.first != rhs.first ? lhs.first > rhs.first : lhs.second < rhs.second;
            });
            std::string out = "owners=" + std::to_string(total);
            const size_t limit = std::min<size_t>(ranked.size(), 12);
            for (size_t n = 0; n < limit; ++n) {
                char opcode[12];
                if (ranked[n].second & 0x100)
                    std::snprintf(opcode, sizeof opcode, " 0f%02x=", ranked[n].second & 0xff);
                else
                    std::snprintf(opcode, sizeof opcode, " %02x=", ranked[n].second);
                out += opcode;
                out += std::to_string(ranked[n].first);
            }
            return out;
        };
        {
            std::vector<std::pair<u64, const std::string *>> reasons;
            for (const auto &[reason, count] : st->baseline_reject_reasons)
                reasons.emplace_back(count, &reason);
            std::sort(reasons.begin(), reasons.end(), [](const auto &lhs, const auto &rhs) {
                return lhs.first != rhs.first ? lhs.first > rhs.first : *lhs.second < *rhs.second;
            });
            std::string out = "kinds=" + std::to_string(reasons.size());
            for (size_t n = 0; n < std::min<size_t>(reasons.size(), 16); ++n)
                out += "; " + std::to_string(reasons[n].first) + "x " + *reasons[n].second;
            add("copy-patch reject reasons", out);
            add("copy-patch cold islands", std::to_string(st->baseline_cold_islands) +
                ", dead outlined words pruned from templates=" +
                std::to_string(native_ci::instruction_template::pruned_outlined_words().load(
                    std::memory_order_relaxed)));
            const auto top = [](const u64 *counts, size_t size, auto &&label) {
                std::vector<std::pair<u64, size_t>> ranked;
                u64 total = 0;
                for (size_t n = 0; n < size; ++n)
                    if (counts[n]) { ranked.emplace_back(counts[n], n); total += counts[n]; }
                std::sort(ranked.begin(), ranked.end(), [](const auto &l, const auto &r) {
                    return l.first != r.first ? l.first > r.first : l.second < r.second;
                });
                std::string text = "calls=" + std::to_string(total);
                for (size_t n = 0; n < std::min<size_t>(ranked.size(), 32); ++n)
                    text += " " + label(ranked[n].second) + "=" + std::to_string(ranked[n].first);
                return text;
            };
            add("x87 exact-service forms", top(st->x87_exact_forms, 1024, [](size_t n) {
                char text[16];
                if (n & 8)
                    std::snprintf(text, sizeof text, "%02x/%zur%zu", static_cast<u32>(0xd8 + (n >> 7)),
                                  (n >> 4) & 7, n & 7);
                else
                    std::snprintf(text, sizeof text, "%02x/%zum", static_cast<u32>(0xd8 + (n >> 7)),
                                  (n >> 4) & 7);
                return std::string(text);
            }));
            add("SIMD exact-service forms", top(st->simd_exact_forms, 4096, [](size_t n) {
                char text[24];
                const u32 rep = static_cast<u32>(n >> 9) & 3u;
                std::snprintf(text, sizeof text, "%s%s0f%02zx%s", rep == 2 ? "f3." : rep == 3 ? "f2." : "",
                              (n & 256) ? "66." : "", n & 255, (n & 2048) ? "m" : "");
                return std::string(text);
            }));
        }
        add("copy-patch missing first opcodes",
            unsupported_summary(st->baseline_unsupported_opcode,
                                st->baseline_unsupported_opcode, false));
        if (st->gameplay_compile_base_valid)
            add("copy-patch gameplay missing first opcodes",
                unsupported_summary(st->baseline_unsupported_opcode,
                                    st->gameplay_baseline_unsupported_opcode_base, true));
        add("compilation catalogue", st->catalog_path.empty() ? "off" :
            st->catalog_path + ", loaded=" + std::to_string(st->catalog_compile_order.size()) +
            ", compiled=" + std::to_string(st->catalog_compiled.load(std::memory_order_relaxed)) +
            ", hits=" + std::to_string(st->catalog_hits) +
            ", ready=" + std::to_string(st->catalog_ready_hits) +
            ", inflight=" + std::to_string(st->catalog_inflight_hits) +
            ", steals=" + std::to_string(st->catalog_live_steals));
        add("admission", std::string("generic-c-cells=") + yesno(st->ccall));
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        char family_mask[24];
        snprintf(family_mask, sizeof family_mask, "%016llx",
                 static_cast<unsigned long long>(st->diagnostics.family_mask));
        add("diagnostic family mask", family_mask);
#endif
#if defined(__aarch64__) && defined(PC_CI_NATIVE_GPR_PIN_CALLER)
        add("resident GPRs", std::to_string(PC_CI_NATIVE_GPR_PIN_CALLER_COUNT) +
                             " caller / " +
                             std::to_string(8 - PC_CI_NATIVE_GPR_PIN_CALLER_COUNT) + " callee");
#endif
#if   defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        const char *dispatch_shape = "hot/slow pointer aperture";
#elif defined(PC_CI_NATIVE_HOST_DISPATCH)
        const char *dispatch_shape = "host dispatch aperture";
#else
        const char *dispatch_shape = "legacy native links";
#endif
        add("block dispatch", std::string(dispatch_shape) +
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
            ", enabled=" + yesno(st->host_dispatch) +
            ", aperture-only=" + yesno(st->host_dispatch_only) +
#endif
            ", retstack=" + yesno(st->retstack) +
            ", l1-linkcache=" + yesno(st->linkcache) +
            ", l2-linkcache=" + yesno(st->slowlink));
#if defined(__aarch64__) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW) && X86_JIT_GPR_PIN_CALLER
        add("source boundary", "normalized deadline, direct aperture jump, separate cold epilogue");
#endif
        add("memory path",
#if defined(PC_CI_RAW_WINDOW) && defined(PC_CI_RAW_WINDOW_WRITES)
            "raw contiguous 4 KiB read/write apertures"
#elif defined(PC_CI_RAW_WINDOW)
            "raw contiguous 4 KiB read aperture, checked writes"
#else
            "checked memory"
#endif
        );
        add("host acceleration",
            st->native_hypercall_plan
                ? "registered scalar 0F FF calls are native interior cells; complex calls use C"
                : "none");
        add("fault recovery", std::string(st->fault_site_meta ? "PC reconstruction map" :
                                                               "staged architectural state") +
            ", ucontext=" + yesno(st->fault_ucontext) +
            ", flag-pin=" + yesno(st->fault_flag_pin) +
#if defined(__aarch64__)
            ", code writes=unchanged resume; changed active source -> CI");
#else
            ", code-write promotion=first fault");
#endif

        const char *note = st->x87notemode == J::X87_NOTE_NONE ? "none" :
                           st->x87notemode == J::X87_NOTE_SHARED ? "packed/shared-helper" :
                           st->x87notemode == J::X87_NOTE_DIRECT                                                             ? "packed/direct-fields" :
                                                                    "packed/deferred-specialized";
        const char *bank = "relative-TOP MIR bank/direct spill";
        add("x87 core", std::string("fast-helpers=") + yesno(st->x87fast) +
            ", resident-inline=" + yesno(st->x87inline) +
            ", bank=" + bank);
        add("x87 note", note);
        add("x87 compare",
#if defined(PC_CI_NATIVE_X87_COMPARE_INLINE)
            "finite MIR inline; special/empty -> exact CI; expands resident-inline eligibility"
#else
            "exact fast helper; does not independently enable resident-inline eligibility"
#endif
        );
        add("x87 FLDCW boundary",
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            "interior by default; relevant admission-class changes dispatch next EIP through aperture"
#else
            "interior cell; later x87 cells use live-control-word fallback"
#endif
        );
        add("MMX bank",
            "block-local fixed-slot MIR cache; recovery-map publication"
        );
#if defined(PC_CI_RUNTIME_PROFILES)
        add("diagnostics", std::string("stats=") + yesno(st->stats));
        add("compile report", yesno(st->compile_report));
        add("native code map", yesno(st->profile_map));
#endif
    }

    return out;
}

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
template<variants V>
void core<V>::native_begin_compile_frame() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st || st->diagnostics.compile_schedule.empty()) return;
        J::activate_compile_frame_schedule(st);
        st->compile_frame_begin = std::chrono::steady_clock::now();
        if (st->compile_frame_replay.empty()) return;
        if (st->compile_frame_index >= st->compile_frame_replay.size()) {
            fprintf(stderr,
                    "[x86-native-frame-schedule] replay exhausted at guest frame %zu\n",
                    st->compile_frame_index);
            std::abort();
        }
        const auto &frame = st->compile_frame_replay[st->compile_frame_index];
        st->replay_start_limit.store(frame.started, std::memory_order_release);
        st->replay_adopt_limit.store(frame.adopted, std::memory_order_release);
        st->replay_frame_open.store(true, std::memory_order_release);
        J::kick_replay_workers(st);
    }
}

template<variants V>
void core<V>::native_pause_compile_frame() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (st && !st->compile_frame_replay.empty())
            st->replay_frame_open.store(false, std::memory_order_release);
    }
}

#endif

#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_CI_NATIVE_CCALL_PROFILE) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
template<variants V>
void core<V>::native_sample_compile_frame() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st) return;
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        if (st->gameplay_compile_base_valid) st->ccall_profile_frames++;
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st->compile_frame_record) {
            const auto now = std::chrono::steady_clock::now();
            const u64 wall_ns = static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now - st->compile_frame_begin) .count());
            fprintf(st->compile_frame_record, "%zu %llu %llu %llu %llu %llu %llu\n",
                    st->compile_frame_index,
                    static_cast<unsigned long long>(std::max<u64>(wall_ns, 1)),
                    static_cast<unsigned long long>(
                        st->submitted.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(
                        st->worker_started.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(
                        st->completed.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(
                        st->adopted.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(
                        st->compile_ns_total.load(std::memory_order_relaxed)));
            fflush(st->compile_frame_record);
            st->compile_frame_index++;
        } else if (!st->compile_frame_replay.empty()) {
            const auto &reference = st->compile_frame_replay[st->compile_frame_index];
            if (st->compile_frame_index == 0 ||
                ((st->compile_frame_index + 1) % 1000) == 0 ||
                st->compile_frame_index + 1 == st->compile_frame_replay.size()) {
                fprintf(stderr,
                        "[x86-native-frame-schedule] frame=%zu allowance=%.3fms "
                        "started=%llu/%llu completed=%llu/%llu adopted=%llu/%llu "
                        "compile=%.3f/%.3fms\n",
                        st->compile_frame_index,
                        static_cast<f64>(reference.wall_ns) / 1e6,
                        static_cast<unsigned long long>(
                            st->worker_started.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(reference.started),
                        static_cast<unsigned long long>(
                            st->completed.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(reference.completed),
                        static_cast<unsigned long long>(
                            st->adopted.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(reference.adopted),
                        static_cast<f64>(
                            st->compile_ns_total.load(std::memory_order_relaxed)) / 1e6,
                        static_cast<f64>(reference.compile_ns) / 1e6);
            }
            st->compile_frame_index++;
        }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->flag_census && (++st->flag_census_frame % 1000) == 0) {
            fprintf(stderr,
                    "nzcv-census-frame=%llu producer=%llu mrs=%llu commit=%llu "
                    "pstate-bool=%llu pstate-branch=%llu packed-branch=%llu "
                    "cfg-branch=%llu cfg-restore=%llu "
                    "source{clobber=%llu branch=%llu call=%llu partial=%llu raw-fault=%llu "
                    "cond=%llu boundary=%llu other=%llu}\n",
                    static_cast<unsigned long long>(st->flag_census_frame),
                    static_cast<unsigned long long>(st->sc_nzcv_producer),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs),
                    static_cast<unsigned long long>(st->sc_nzcv_commit),
                    static_cast<unsigned long long>(st->sc_nzcv_pstate_bool),
                    static_cast<unsigned long long>(st->sc_nzcv_pstate_branch),
                    static_cast<unsigned long long>(st->sc_nzcv_packed_branch),
                    static_cast<unsigned long long>(st->sc_nzcv_cfg_branch),
                    static_cast<unsigned long long>(st->sc_nzcv_cfg_restore),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[0]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[1]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[2]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[3]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[4]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[5]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[6]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[7]));
        }
        if (st->compile_report)
            st->compile_report_frame.fetch_add(1, std::memory_order_relaxed);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st->diagnostics.report_attempt_frames) {
            const u64 attempts = st->attempts.load(std::memory_order_relaxed);
            const i64 delta = static_cast<i64>(attempts) -
                              static_cast<i64>(st->attempt_frame_last);
            fprintf(stderr, "[x86-native-attempt-frame] frame=%llu total=%llu delta=%lld\n",
                    static_cast<unsigned long long>(st->attempt_frame_seq++),
                    static_cast<unsigned long long>(attempts),
                    static_cast<long long>(delta));
            st->attempt_frame_last = attempts;
        }
#endif
    }
}

#endif

#if defined(PC_CI_RUNTIME_PROFILES)
template<variants V>
void core<V>::native_sample_admission_frame() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st || !st->admission_census) return;
        auto sample = st->admission_frame;
        sample.native_entries = st->entries_native - st->admission_native_entry_base;
        st->admission_native_entry_base = st->entries_native;
        st->admission_frames.push_back(sample);
        st->admission_frame = {};
    }
}

#endif

template<variants V>
void core<V>::native_reset_measurement_segment() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st) return;
        if (st->para_report) {
            st->para_report_gameplay = true; st->para_report_entry_base = st->para_entries;
            std::fill(std::begin(st->para_reject_entries), std::end(st->para_reject_entries), 0);
            std::fill(std::begin(st->para_opcode_entries), std::end(st->para_opcode_entries), 0);
            for (auto &counter : st->para_reject_compiles) counter.store(0, std::memory_order_relaxed);
            for (auto &counter : st->para_opcode_compiles) counter.store(0, std::memory_order_relaxed);
        }
        st->gameplay_compile_ns_base = st->compile_ns_total.load(std::memory_order_relaxed);
        st->gameplay_compiles_base = st->compiles.load(std::memory_order_relaxed);
        st->gameplay_baseline_attempts_base = st->baseline_attempts;
        st->gameplay_baseline_attempt_ns_base = st->baseline_attempt_ns;
        st->gameplay_baseline_compiles_base = st->baseline_compiles;
        st->gameplay_baseline_rejects_base = st->baseline_rejects;
        st->gameplay_baseline_unsupported_opcode_base =
            st->baseline_unsupported_opcode;
        st->gameplay_baseline_publish_failures_base = st->baseline_publish_failures;
#if defined(PC_CI_RUNTIME_PROFILES)
        st->gameplay_mir_insns_base = st->mir_insns.load(std::memory_order_relaxed);
        st->gameplay_snapshot_count_base = st->snapshot_count;
        st->gameplay_snapshot_ns_base = st->snapshot_ns_total.load(std::memory_order_relaxed);
        st->gameplay_frontend_ns_base = st->frontend_ns_total.load(std::memory_order_relaxed);
        st->gameplay_mir_ns_base = st->mir_ns_total.load(std::memory_order_relaxed);
        st->gameplay_finalize_ns_base = st->finalize_ns_total.load(std::memory_order_relaxed);
        st->gameplay_adopt_ns_base = st->adopt_ns_total.load(std::memory_order_relaxed);
        st->gameplay_adopt_count_base = st->adopt_count.load(std::memory_order_relaxed);
        st->gameplay_submitted_base = st->submitted.load(std::memory_order_relaxed);
        st->gameplay_completed_base = st->completed.load(std::memory_order_relaxed);
        st->gameplay_adopted_base = st->adopted;
        st->gameplay_attaches_base = st->attaches;
        st->gameplay_reattaches_base = st->reattaches;
        st->gameplay_cold_base = st->cold_submitted;
        st->gameplay_promoted_base = st->promoted_pops.load(std::memory_order_relaxed);
        st->gameplay_raw_promotions_base = st->raw_write_promotions;
        st->gameplay_checked_base = st->checked_memory_promotions;
        st->gameplay_q4_base = st->q4_recompiles;
        st->gameplay_outstanding_base = J::outstanding(st);
        for (u32 n = 0; n < 6; n++) st->gameplay_sc_div_base[n] = st->sc_div[n];
        st->gameplay_submitted_artifacts.clear();
        st->gameplay_new_physical = 0;
        st->gameplay_new_content = 0;
        st->gameplay_new_shape = 0;
#endif
        st->gameplay_compile_base_valid = true;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->admission_census) {
            st->admission_frame = {};
            st->admission_frames.clear();
            st->admission_native_entry_base = st->entries_native;
            st->admission_unique_rejected.clear();
            st->admission_unique_x87.clear();
            st->admission_unique_mmx.clear();
            st->admission_x87_narrow_rejected.clear();
        }
#endif
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        std::fill(std::begin(st->ccall_exec), std::end(st->ccall_exec), 0);
        std::fill(std::begin(st->hypercall_exec), std::end(st->hypercall_exec), 0);
        std::fill(std::begin(st->string_exec), std::end(st->string_exec), 0);
        std::fill(std::begin(st->x87fast_exec), std::end(st->x87fast_exec), 0);
        std::fill(std::begin(st->x87fast_rf_exec), std::end(st->x87fast_rf_exec), 0);
        std::fill(std::begin(st->x87fast_fallback_exec),
                  std::end(st->x87fast_fallback_exec), 0);
        std::fill(std::begin(st->x87fast_reason_kind_exec),
                  std::end(st->x87fast_reason_kind_exec), 0);
        std::fill(std::begin(st->ccall_helper), std::end(st->ccall_helper), 0);
        std::fill_n(st->ccall_sites.get(), J::state::ccall_site_slots,
                    typename J::state::ccall_site_sample{});
        st->ccall_site_overflow = 0;
        std::fill(std::begin(st->ccall_boundary_success),
                  std::end(st->ccall_boundary_success), 0);
        std::fill(std::begin(st->ccall_boundary_exit),
                  std::end(st->ccall_boundary_exit), 0);
        std::memset(st->ccall_boundary_input, 0, sizeof st->ccall_boundary_input);
        std::fill(std::begin(st->ccall_aperture_after),
                  std::end(st->ccall_aperture_after), 0);
        std::fill(std::begin(st->ccall_aperture_publish),
                  std::end(st->ccall_aperture_publish), 0);
        std::fill(std::begin(st->ccall_aperture_fallback_stage),
                  std::end(st->ccall_aperture_fallback_stage), 0);
        std::memset(st->ccall_mem_seg, 0, sizeof st->ccall_mem_seg);
        std::memset(st->ccall_mem_width, 0, sizeof st->ccall_mem_width);
        std::fill(std::begin(st->ccall_mem_flat), std::end(st->ccall_mem_flat), 0);
        std::fill(std::begin(st->ccall_mem_straddle),
                  std::end(st->ccall_mem_straddle), 0);
        std::memset(st->ccall_mem_linear_bin, 0, sizeof st->ccall_mem_linear_bin);
        std::fill(std::begin(st->ccall_mem_checked),
                  std::end(st->ccall_mem_checked), 0);
        std::fill_n(st->ccall_write_pages.get(), J::state::ccall_write_page_slots,
                    typename J::state::ccall_write_page_sample{});
        st->ccall_write_page_overflow = 0;
        std::fill_n(st->ccall_write_phys_pages.get(), J::state::ccall_write_page_slots,
                    typename J::state::ccall_write_page_sample{});
        st->ccall_write_phys_page_overflow = 0;
        st->ccall_write_phys_unresolved = 0;
        st->ccall_write_phys_nonram = 0;
        st->x87_spill_slots = 0;
        st->ccall_profile_frames = 0;
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        st->fistp64_bail_empty = 0;
        st->fistp64_bail_special = 0;
        st->fistp64_bail_low = 0;
        st->fistp64_bail_high = 0;
#endif
    }
}
