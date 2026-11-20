#if defined(PC_CI_RUNTIME_PROFILES)
template<variants V>
void core<V>::configure_runtime_profiles(const runtime_profile_config &options) {
    const auto enabled = [](runtime_profile_config::scope scope) {
        return scope != runtime_profile_config::scope::off;
    };
    ci_profile = enabled(options.interpreter) ? std::make_unique<ci_profile_state>() : nullptr;
    block_current_profile = enabled(options.block_validation)
        ? std::make_unique<block_current_profile_state>() : nullptr;
    ci_profile_segmented = options.interpreter == runtime_profile_config::scope::segmented;
    block_current_profile_segmented = options.block_validation == runtime_profile_config::scope::segmented;
    count_ctrans = options.transitions || options.report_frames;
    trace_ctrans_frames = options.report_frames;
    native_frame_coverage = options.frame_coverage;
    block_hotness_enabled = block_hotness_profile = options.block_hotness;
    logical_block_profile = options.block_hotness
        ? std::make_unique<std::unordered_map<logical_block_key, logical_block_hotness,
                                             logical_block_key_hash>>() : nullptr;
    tlb_profile = options.translations ? std::make_unique<tlb_profile_state>() : nullptr;
    flag_profile = options.flags ? std::make_unique<flag_profile_state>() : nullptr;
    fpu.enable_profile(options.x87);
    ci_division_census_enabled = options.division;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    aperture_state_profile = options.aperture_path.empty() ? nullptr
        : std::make_unique<aperture_profile>(options.aperture_path.c_str(), this);
#endif
#if defined(X86_SLOW_PROFILE)
    slow_census = options.slow_path.empty() ? nullptr
        : std::make_unique<slow_profile>(options.slow_path.c_str());
    if (slow_census) {
        const char *segments[] = {"ES", "CS", "SS", "DS", "FS", "GS"};
        for (u32 s = 0; s < 6; ++s) {
            for (const auto &[name, mask] : {
                    std::pair{"flat", NSM_FLAT0}, {"flat-write", NSM_FLATW0},
                    {"expand-down", NSM_ED0}, {"expand-down-write", NSM_EDW0},
                    {"ordinary-segment", NSM_SEG0}, {"ordinary-write", NSM_SEGW0}})
                slow_census->label((std::string(name) + "-" + segments[s]).c_str(), mask << s);
        }
        for (const auto &[name, mask] : {
                std::pair{"SS32", NSM_SS32}, {"CS4G", NSM_CS4G}, {"paging", NSM_PG},
                {"alignment-check-disabled", NSM_AC_OFF}, {"host-MMU", NSM_HOST_MMU},
                {"EL1-direct", NSM_EL1_DIRECT}, {"protected-not-VM86", NSM_PROT_NOT_V86},
                {"CS32", NSM_CS32}, {"unadopted-sentinel", NSM_UNADOPTED}})
            slow_census->label(name, mask);
    }
#endif
}

template<variants V>
void core<V>::dump_tlb_profile() const {
    if (!tlb_profile) return;
    const auto &p = *tlb_profile;
    fprintf(stderr,
            "\n=== x86 TLB-flush profile ===\n"
            "reset=%llu CR3=%llu (same=%llu) CR0.PG=%llu INVLPG=%llu "
            "total=%llu first-write-D=%llu CR3-sequence=%016llx\n",
            static_cast<unsigned long long>(p.reset_flushes),
            static_cast<unsigned long long>(p.cr3_writes),
            static_cast<unsigned long long>(p.cr3_same),
            static_cast<unsigned long long>(p.cr0_paging_changes),
            static_cast<unsigned long long>(p.invlpgs),
            static_cast<unsigned long long>(p.reset_flushes + p.cr3_writes +
                                            p.cr0_paging_changes + p.invlpgs),
            static_cast<unsigned long long>(p.dirty_transitions),
            static_cast<unsigned long long>(p.cr3_sequence));
}

template<variants V>
void core<V>::dump_block_current_profile() const {
    if (!block_current_profile) return;
    const auto &p = *block_current_profile;
    const u64 current_calls = p.calls[0] + p.calls[1] + p.calls[2];
    const u64 current_accounted = p.identity_stale[0] + p.identity_stale[1] +
                                  p.identity_stale[2] + p.identity_stale[3] +
                                  p.unchanged + p.hash_equal + p.hash_different;
    fprintf(stderr,
            "\n=== x86 retained-block currentness profile ===\n"
            "calls=%llu begin/native-link/generic-link=%llu/%llu/%llu "
            "identity-stale(i/p/e/m)=%llu/%llu/%llu/%llu\n"
            "page-checks=%llu unchanged=%llu version-mismatch blocks/pages=%llu/%llu "
            "hash calls/equal/different=%llu/%llu/%llu bytes=%llu avg=%.2f "
            "mark/rearm/version-advance=%llu/%llu/%llu native-reattach=%llu "
            "accounted=%llu delta=%lld\n",
            static_cast<unsigned long long>(current_calls),
            static_cast<unsigned long long>(p.calls[0]),
            static_cast<unsigned long long>(p.calls[1]),
            static_cast<unsigned long long>(p.calls[2]),
            static_cast<unsigned long long>(p.identity_stale[0]),
            static_cast<unsigned long long>(p.identity_stale[1]),
            static_cast<unsigned long long>(p.identity_stale[2]),
            static_cast<unsigned long long>(p.identity_stale[3]),
            static_cast<unsigned long long>(p.page_checks),
            static_cast<unsigned long long>(p.unchanged),
            static_cast<unsigned long long>(p.version_mismatch_blocks),
            static_cast<unsigned long long>(p.version_mismatch_pages),
            static_cast<unsigned long long>(p.hash_calls),
            static_cast<unsigned long long>(p.hash_equal),
            static_cast<unsigned long long>(p.hash_different),
            static_cast<unsigned long long>(p.hash_bytes),
            p.hash_calls ? static_cast<f64>(p.hash_bytes) / p.hash_calls : 0.0,
            static_cast<unsigned long long>(p.mark_calls),
            static_cast<unsigned long long>(p.protection_rearms),
            static_cast<unsigned long long>(p.page_versions_advanced),
            static_cast<unsigned long long>(p.native_reattach),
            static_cast<unsigned long long>(current_accounted),
            static_cast<long long>(current_calls) -
                static_cast<long long>(current_accounted));
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    size_t occupied_front = 0;
    if (persistent_front_cache)
        for (u32 n = 0; n < persistent_front_cache_size; n++)
            occupied_front += persistent_front_cache[n] != nullptr;
    fprintf(stderr,
            "persistent topology: owners=%zu current-keys=%zu historical-variants=%zu "
            "slabs=%zu front-occupied=%zu index-buckets=%zu load=%.3f\n",
            persistent_block_count, persistent_current.size(),
            persistent_block_count > persistent_current.size()
                ? persistent_block_count - persistent_current.size() : 0,
            persistent_slabs.size(), occupied_front, persistent_index.bucket_count(),
            static_cast<f64>(persistent_index.load_factor()));
#endif
}

template<variants V>
void core<V>::dump_ci_profile() const {
    if (!ci_profile) return;
    const auto &p = *ci_profile;
    const f64 seconds = static_cast<f64>(p.host_ns) / 1'000'000'000.0;
    fprintf(stderr,
            "\n=== x86 CI/MMU profile ===\n"
            "retired=%llu active_host=%.3fs rate=%.2f MIPS\n"
            "step driver: cached-cell=%llu ordinary-decode=%llu forced-generic=%llu\n"
            "block build: attempts=%llu success=%llu physical-miss=%llu compile-fail=%llu "
            "quarantine=%llu\n"
            "block miss: empty=%llu physical-alias=%llu mapping-alias=%llu mode-alias=%llu "
            "code-change=%llu\n"
            "persistent lookup begin/link: front-probes=%llu/%llu hits=%llu/%llu "
            "empty=%llu/%llu rejected=%llu/%llu current=%llu/%llu history=%llu/%llu\n"
            "chain guard: no-host-MMU=%llu required-mask=%llu native-bail=%llu\n"
            "xlate=%llu paged=%llu xlate/retired=%.3f\n"
            "software MMU: lookups=%llu hits=%llu (%.2f%%) "
            "writes=%llu hits=%llu (%.2f%%)\n",
            static_cast<unsigned long long>(p.retired), seconds,
            seconds ? static_cast<f64>(p.retired) / seconds / 1'000'000.0 : 0.0,
            static_cast<unsigned long long>(p.step_cached_cells),
            static_cast<unsigned long long>(p.step_ordinary_decode),
            static_cast<unsigned long long>(p.step_forced_generic),
            static_cast<unsigned long long>(p.pending_block_builds),
            static_cast<unsigned long long>(p.pending_block_successes),
            static_cast<unsigned long long>(p.pending_block_physical_misses),
            static_cast<unsigned long long>(p.pending_block_compile_failures),
            static_cast<unsigned long long>(p.pending_block_quarantine_bails),
            static_cast<unsigned long long>(p.block_miss_empty),
            static_cast<unsigned long long>(p.block_miss_physical_alias),
            static_cast<unsigned long long>(p.block_miss_mapping_alias),
            static_cast<unsigned long long>(p.block_miss_mode_alias),
            static_cast<unsigned long long>(p.block_miss_code_change),
            static_cast<unsigned long long>(p.persistent_front_probes[0]),
            static_cast<unsigned long long>(p.persistent_front_probes[1]),
            static_cast<unsigned long long>(p.persistent_front_hits[0]),
            static_cast<unsigned long long>(p.persistent_front_hits[1]),
            static_cast<unsigned long long>(p.persistent_front_empty[0]),
            static_cast<unsigned long long>(p.persistent_front_empty[1]),
            static_cast<unsigned long long>(p.persistent_front_rejected[0]),
            static_cast<unsigned long long>(p.persistent_front_rejected[1]),
            static_cast<unsigned long long>(p.persistent_current_hits[0]),
            static_cast<unsigned long long>(p.persistent_current_hits[1]),
            static_cast<unsigned long long>(p.persistent_history_hits[0]),
            static_cast<unsigned long long>(p.persistent_history_hits[1]),
            static_cast<unsigned long long>(p.chain_guard_no_host_mmu),
            static_cast<unsigned long long>(p.chain_guard_required_mask),
            static_cast<unsigned long long>(p.chain_guard_native_bail),
            static_cast<unsigned long long>(p.xlate_calls),
            static_cast<unsigned long long>(p.paged_xlate_calls),
            p.retired ? static_cast<f64>(p.xlate_calls) / p.retired : 0.0,
            static_cast<unsigned long long>(p.software_mmu_lookups),
            static_cast<unsigned long long>(p.software_mmu_hits),
            p.software_mmu_lookups
                ? 100.0 * static_cast<f64>(p.software_mmu_hits) /
                      p.software_mmu_lookups
                : 0.0,
            static_cast<unsigned long long>(p.software_mmu_write_lookups),
            static_cast<unsigned long long>(p.software_mmu_write_hits),
            p.software_mmu_write_lookups
                ? 100.0 * static_cast<f64>(p.software_mmu_write_hits) /
                      p.software_mmu_write_lookups
                : 0.0);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    size_t occupied_front = 0;
    if (persistent_front_cache)
        for (u32 n = 0; n < persistent_front_cache_size; n++)
            occupied_front += persistent_front_cache[n] != nullptr;
    fprintf(stderr,
            "persistent topology: owners=%zu current-keys=%zu historical-variants=%zu "
            "slabs=%zu front-occupied=%zu index-buckets=%zu load=%.3f\n",
            persistent_block_count, persistent_current.size(),
            persistent_block_count > persistent_current.size()
                ? persistent_block_count - persistent_current.size() : 0,
            persistent_slabs.size(), occupied_front, persistent_index.bucket_count(),
            static_cast<f64>(persistent_index.load_factor()));
#endif
    fprintf(stderr, "compile-failure first-opcode page tail:");
    for (u32 distance = 0; distance < 15; distance++)
        if (p.pending_block_failure_page_tail[distance])
            fprintf(stderr, " end-%u=%llu", distance,
                    static_cast<unsigned long long>(
                        p.pending_block_failure_page_tail[distance]));
    fprintf(stderr, " earlier=%llu\n",
            static_cast<unsigned long long>(p.pending_block_failure_page_tail[15]));
    {
        auto P = [&](u8 op) { return p.opcode[op]; };
        auto Fo = [&](u8 o2) { return p.opcode0f[o2]; };
        const u64 seg = P(0x8E) + P(0x07) + P(0x17) + P(0x1F) + P(0xC4) + P(0xC5) +
                        Fo(0xA1) + Fo(0xA9) + Fo(0xB2) + Fo(0xB4) + Fo(0xB5); // MOV/POP Sreg, L*S
        const u64 farx = P(0x9A) + P(0xEA) + P(0xCA) + P(0xCB); // far CALL/JMP/RET
        const u64 intr = P(0xCC) + P(0xCD) + P(0xCE) + P(0xCF); // INT/INTO/IRET
        const u64 crdr = Fo(0x20) + Fo(0x21) + Fo(0x22) + Fo(0x23); // MOV CR/DR
        const u64 sysd = Fo(0x00) + Fo(0x01); // LLDT/LTR/LGDT/LIDT/...
        const u64 popf = P(0x9D), hlt = P(0xF4);
        u64 x87 = 0; for (u32 o = 0xD8; o <= 0xDF; o++) x87 += p.opcode[o];
        u64 str = 0; for (u32 o = 0xA4; o <= 0xA7; o++) str += p.opcode[o];
        for (u32 o = 0xAA; o <= 0xAF; o++) str += p.opcode[o];
        const u64 cls = seg + farx + intr + crdr + sysd + popf + hlt + x87 + str;
        fprintf(stderr, "--- native->C transitions by class (of %llu total C-exec) ---\n",
                static_cast<unsigned long long>(p.retired));
        const struct { const char *nm; u64 v; } cats[] = {
            {"segment-load", seg}, {"far-xfer", farx}, {"int/iret", intr}, {"mov-cr/dr", crdr},
            {"sys-desc", sysd}, {"popf", popf}, {"hlt", hlt}, {"x87", x87}, {"string", str},
            {"(other)", p.retired > cls ? p.retired - cls : 0},
        };
        for (const auto &c : cats)
            if (c.v)
                fprintf(stderr, "  %-13s %14llu  %8.5f%% of C-exec\n", c.nm,
                        static_cast<unsigned long long>(c.v),
                        p.retired ? 100.0 * static_cast<f64>(c.v) / static_cast<f64>(p.retired)
                                  : 0.0);
    }
    constexpr u32 sizes[] = {1024, 2048, 4096};
    for (u32 n = 0; n < 3; n++) {
        const u64 total = p.simulated_hits[n] + p.simulated_misses[n];
        fprintf(stderr, "TLB locality %4u: hits=%llu misses=%llu hit-rate=%.2f%%\n", sizes[n],
                static_cast<unsigned long long>(p.simulated_hits[n]),
                static_cast<unsigned long long>(p.simulated_misses[n]),
                total ? 100.0 * static_cast<f64>(p.simulated_hits[n]) / total : 0.0);
    }
    fprintf(stderr,
            "TLB retained 2048: hits=%llu misses=%llu (flush-model misses=%llu, "
            "retention ceiling=%lld misses)\n",
            static_cast<unsigned long long>(p.ret_hits),
            static_cast<unsigned long long>(p.ret_misses),
            static_cast<unsigned long long>(p.simulated_misses[1]),
            static_cast<long long>(p.simulated_misses[1]) -
                static_cast<long long>(p.ret_misses));
    fprintf(stderr,
            "CR3 writes=%llu distinct=%zu INVLPG=%llu PT pages=%llu\n"
            "4K straddles: reads=%llu writes=%llu\n"
            "REP RAM batches: calls=%llu iterations=%llu bytes=%llu\n",
            static_cast<unsigned long long>(p.cr3_writes), p.distinct_cr3.size(),
            static_cast<unsigned long long>(p.invlpgs),
            static_cast<unsigned long long>(p.page_table_pages),
            static_cast<unsigned long long>(p.page_straddling_reads),
            static_cast<unsigned long long>(p.page_straddling_writes),
            static_cast<unsigned long long>(p.string_batch_calls),
            static_cast<unsigned long long>(p.string_batch_iterations),
            static_cast<unsigned long long>(p.string_batch_bytes));

    auto dump_rep_hist = [](const char *name, const auto &hist) {
        std::vector<std::pair<u32, u64>> values(hist.begin(), hist.end());
        std::sort(values.begin(), values.end(), [](const auto &a, const auto &b) {
            return a.first < b.first;
        });
        u64 samples = 0;
        long double sum = 0;
        for (const auto &[value, count] : values) {
            samples += count;
            sum += static_cast<long double>(value) * count;
        }
        auto percentile = [&](u32 numerator, u32 denominator) {
            if (!samples) return 0u;
            const u64 target = (samples * numerator + denominator - 1) / denominator;
            u64 cumulative = 0;
            for (const auto &[value, count] : values) {
                cumulative += count;
                if (cumulative >= target) return value;
            }
            return values.back().first;
        };
        fprintf(stderr,
                "REP %-17s samples=%llu mean=%.3Lf p1=%u p50=%u p95=%u p99=%u max=%u\n",
                name, static_cast<unsigned long long>(samples), samples ? sum / samples : 0.0L,
                percentile(1, 100), percentile(50, 100), percentile(95, 100),
                percentile(99, 100), values.empty() ? 0 : values.back().first);
        if (!samples) return;
        constexpr u32 thresholds[] = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 4096};
        fprintf(stderr, "  entries above threshold:");
        for (u32 threshold : thresholds) {
            u64 above = 0;
            long double work = 0;
            for (const auto &[value, count] : values) {
                if (value <= threshold) continue;
                above += count;
                work += static_cast<long double>(value) * count;
            }
            fprintf(stderr, " >%u=%.2Lf%%/%.2Lf%%work", threshold,
                    100.0L * above / samples, sum ? 100.0L * work / sum : 0.0L);
        }
        fputc('\n', stderr);
    };
    fprintf(stderr, "--- dynamic REP census ---\n");
    dump_rep_hist("entry remaining", p.rep_entry_hist);
    dump_rep_hist("slice retired", p.rep_slice_hist);
    dump_rep_hist("scheduler budget", p.rep_budget_hist);
    dump_rep_hist("logical requested", p.rep_logical_requested_hist);
    dump_rep_hist("logical retired", p.rep_logical_retired_hist);
    fprintf(stderr, "REP logical joins abandoned=%llu active-at-end=%u\n",
            static_cast<unsigned long long>(p.rep_logical_abandoned), p.rep_logical_active);
    for (u32 opcode : {0x6Cu, 0x6Du, 0x6Eu, 0x6Fu, 0xA4u, 0xA5u, 0xA6u, 0xA7u,
                       0xAAu, 0xABu, 0xACu, 0xADu, 0xAEu, 0xAFu}) {
        std::unordered_map<u32, u64> entry, slice;
        for (const auto &[key, count] : p.rep_entry_opcode_hist)
            if (static_cast<u32>(key >> 32) == opcode) entry[static_cast<u32>(key)] += count;
        for (const auto &[key, count] : p.rep_slice_opcode_hist)
            if (static_cast<u32>(key >> 32) == opcode) slice[static_cast<u32>(key)] += count;
        if (entry.empty()) continue;
        char label[32];
        snprintf(label, sizeof label, "opcode %02X entry", opcode);
        dump_rep_hist(label, entry);
        snprintf(label, sizeof label, "opcode %02X slice", opcode);
        dump_rep_hist(label, slice);
    }

    struct opcode_count { u32 encoding; u64 count; };
    std::vector<opcode_count> counts;
    for (u32 op = 0; op < 256; op++) {
        if (p.opcode[op]) counts.push_back({op, p.opcode[op]});
        if (op != 0x0F && p.opcode0f[op])
            counts.push_back({0x0F00u | op, p.opcode0f[op]});
    }
    std::sort(counts.begin(), counts.end(),
              [](const auto &a, const auto &b) { return a.count > b.count; });
    fprintf(stderr, "top opcodes:");
    for (u32 n = 0; n < std::min<size_t>(counts.size(), 24); n++) {
        if (counts[n].encoding > 0xFF)
            fprintf(stderr, " 0F%02X=%llu", counts[n].encoding & 0xFF,
                    static_cast<unsigned long long>(counts[n].count));
        else
            fprintf(stderr, " %02X=%llu", counts[n].encoding,
                    static_cast<unsigned long long>(counts[n].count));
    }
    fputc('\n', stderr);

    std::vector<opcode_count> secondary_counts;
    for (u32 op = 0; op < 256; op++)
        if (p.opcode0f[op]) secondary_counts.push_back({op, p.opcode0f[op]});
    std::sort(secondary_counts.begin(), secondary_counts.end(),
              [](const auto &a, const auto &b) { return a.count > b.count; });
    fprintf(stderr, "top 0F opcodes:");
    for (u32 n = 0; n < std::min<size_t>(secondary_counts.size(), 24); n++)
        fprintf(stderr, " %02X=%llu", secondary_counts[n].encoding,
                static_cast<unsigned long long>(secondary_counts[n].count));
    fputc('\n', stderr);

    const auto print_path_opcodes = [](const char *label, const u64 *primary,
                                       const u64 *secondary) {
        std::vector<opcode_count> path_counts;
        for (u32 op = 0; op < 256; op++) {
            if (op != 0x0F && primary[op]) path_counts.push_back({op, primary[op]});
            if (secondary[op]) path_counts.push_back({0x0F00u | op, secondary[op]});
        }
        std::sort(path_counts.begin(), path_counts.end(),
                  [](const auto &a, const auto &b) { return a.count > b.count; });
        fprintf(stderr, "%s:", label);
        for (u32 n = 0; n < std::min<size_t>(path_counts.size(), 24); n++) {
            const auto &entry = path_counts[n];
            if (entry.encoding > 0xFF)
                fprintf(stderr, " 0F%02X=%llu", entry.encoding & 0xFF,
                        static_cast<unsigned long long>(entry.count));
            else
                fprintf(stderr, " %02X=%llu", entry.encoding,
                        static_cast<unsigned long long>(entry.count));
        }
        fputc('\n', stderr);
    };
    print_path_opcodes("ordinary-driver opcodes", p.ordinary_opcode, p.ordinary_opcode0f);
    print_path_opcodes("failed-build first opcodes", p.failed_start_opcode,
                       p.failed_start_opcode0f);

    fprintf(stderr, "cached x87 memory cells: checked=%llu flat=%llu ED0=%llu\n",
            static_cast<unsigned long long>(p.x87_memory_guard_cells[0]),
            static_cast<unsigned long long>(p.x87_memory_guard_cells[1]),
            static_cast<unsigned long long>(p.x87_memory_guard_cells[2]));
    fprintf(stderr, "cached MOV 88-8B specializations:\n");
    for (u32 op_index = 0; op_index < 4; op_index++) {
        const u32 op = 0x88 + op_index;
        for (u32 osize32 = 0; osize32 < 2; osize32++)
            for (u32 register_form = 0; register_form < 2; register_form++)
                for (u32 guard = 0; guard < 4; guard++) {
                    const u64 count = p.mov_form[op_index][osize32][register_form][guard];
                    if (!count) continue;
                    const u32 width = (op == 0x88 || op == 0x8A) ? 8 : osize32 ? 32 : 16;
                    const bool load = op == 0x8A || op == 0x8B;
                    fprintf(stderr, "  %02X %-5s %2u-bit %-13s %14llu\n", op,
                            load ? "load" : "store", width,
                            register_form ? "register" : guard == 1 ? "flat-guarded" :
                                guard == 2                        ? "ED0-guarded" : guard == 3                        ? "segmented" : "checked-memory",
                            static_cast<unsigned long long>(count));
                }
    }
    fprintf(stderr, "cached MOV fixed-A32 executions: checked=%llu flat=%llu ED0=%llu\n",
            static_cast<unsigned long long>(p.mov_fixed_a32[0]),
            static_cast<unsigned long long>(p.mov_fixed_a32[1]),
            static_cast<unsigned long long>(p.mov_fixed_a32[2]));
    static constexpr const char *mov_shape_names[] = {
        "guarded-specialization", "unguarded-flat-eligible", "expand-down-base0", "general"
    };
    fprintf(stderr, "cached MOV memory runtime shapes:\n");
    for (u32 write = 0; write < 2; write++)
        for (u32 shape = 0; shape < 4; shape++)
            if (p.mov_memory_shape[write][shape])
                fprintf(stderr, "  %-5s %-25s %14llu\n", write ? "write" : "read",
                        mov_shape_names[shape],
                        static_cast<unsigned long long>(p.mov_memory_shape[write][shape]));

    static constexpr const char *ea_shape_names[] = {
        "absolute-zero", "base", "index", "base+index",
        "absolute+disp", "base+disp", "index+disp", "base+index+disp"
    };
    static constexpr const char *register_names[] = {
        "EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI", "none"
    };
    static constexpr const char *segment_names[] = {
        "ES", "CS", "SS", "DS", "FS", "GS", "seg6", "seg7"
    };
    static constexpr const char *ea_form_names[] = {
        "absolute", "base", "index", "base+index"
    };
    static constexpr const char *segment_provenance_names[] = {
        "default-DS", "default-SS", "override-ES", "override-CS",
        "override-SS", "override-DS", "override-FS", "override-GS"
    };
    fprintf(stderr, "cached MOV effective-address census:\n");
    for (u32 op_index = 0; op_index < 4; op_index++) {
        const u32 op = 0x88 + op_index;
        fprintf(stderr, "  %02X shapes:", op);
        for (u32 address32 = 0; address32 < 2; address32++)
            for (u32 shape = 0; shape < 8; shape++)
                if (p.mov_ea_shape[op_index][address32][shape])
                    fprintf(stderr, " a%u/%s=%llu", address32 ? 32u : 16u,
                            ea_shape_names[shape],
                            static_cast<unsigned long long>(
                                p.mov_ea_shape[op_index][address32][shape]));
        fputc('\n', stderr);
        for (u32 which = 0; which < 2; which++) {
            fprintf(stderr, "  %02X %s:", op, which ? "index" : "base");
            for (u32 reg = 0; reg < 9; reg++)
                if (p.mov_ea_register[op_index][which][reg])
                    fprintf(stderr, " %s=%llu", register_names[reg],
                            static_cast<unsigned long long>(
                                p.mov_ea_register[op_index][which][reg]));
            fputc('\n', stderr);
        }
        fprintf(stderr, "  %02X displacement: zero=%llu signed8=%llu other=%llu\n", op,
                static_cast<unsigned long long>(p.mov_ea_displacement[op_index][0]),
                static_cast<unsigned long long>(p.mov_ea_displacement[op_index][1]),
                static_cast<unsigned long long>(p.mov_ea_displacement[op_index][2]));
        fprintf(stderr, "  %02X index scale:", op);
        for (u32 scale = 0; scale < 4; scale++)
            if (p.mov_ea_scale[op_index][scale])
                fprintf(stderr, " x%u=%llu", 1u << scale,
                        static_cast<unsigned long long>(p.mov_ea_scale[op_index][scale]));
        fputc('\n', stderr);
        fprintf(stderr, "  %02X segment:", op);
        for (u32 seg = 0; seg < 8; seg++)
            if (p.mov_ea_segment[op_index][seg])
                fprintf(stderr, " %s=%llu", segment_names[seg],
                        static_cast<unsigned long long>(p.mov_ea_segment[op_index][seg]));
        fprintf(stderr, " page-contained=%llu crossing/wrapping=%llu\n",
                static_cast<unsigned long long>(p.mov_ea_page_shape[op_index][0]),
                static_cast<unsigned long long>(p.mov_ea_page_shape[op_index][1]));
        fprintf(stderr, "  %02X joint:\n", op);
        for (u32 osize32 = 0; osize32 < 2; osize32++)
            for (u32 guard = 0; guard < 4; guard++)
                for (u32 address32 = 0; address32 < 2; address32++)
                    for (u32 form = 0; form < 4; form++)
                        for (u32 displacement = 0; displacement < 2; displacement++)
                            for (u32 segment = 0; segment < 8; segment++) {
                                const u64 count = p.mov_ea_joint[op_index][osize32][guard]
                                                               [address32][form]
                                                               [displacement][segment];
                                if (!count) continue;
                                fprintf(stderr,
                                        "    o%u guard%u a%u %s %s %s=%llu\n",
                                        osize32 ? 32u : 16u, guard,
                                        address32 ? 32u : 16u, ea_form_names[form],
                                        displacement ? "disp" : "zero-disp",
                                        segment_provenance_names[segment],
                                        static_cast<unsigned long long>(count));
                            }
    }

    static constexpr u8 cold_primary[] = {0x62, 0x63, 0x8C, 0x8E, 0x8F, 0xC4, 0xC5};
    static constexpr u8 cold_0f[] = {
        0x00, 0x01, 0x02, 0x03, 0x20, 0x21, 0x22, 0x23,
        0xB2, 0xB4, 0xB5, 0xC7,
    };
    fprintf(stderr, "candidate shared primary:");
    for (u8 op : cold_primary)
        fprintf(stderr, " %02X=%llu", op,
                static_cast<unsigned long long>(p.opcode[op]));
    fprintf(stderr, "\ncandidate shared 0F:");
    for (u8 op : cold_0f)
        fprintf(stderr, " %02X=%llu", op,
                static_cast<unsigned long long>(p.opcode0f[op]));
    fputc('\n', stderr);
}

template<variants V>
void core<V>::dump_flag_profile() const {
    if (!flag_profile) return;
    const auto &p = *flag_profile;
    static constexpr const char *flag_names[] = {"CF", "PF", "AF", "ZF", "SF", "OF"};
    static constexpr const char *producer_names[] = {
        "add", "adc", "sub/cmp", "sbb", "logic/test", "inc/dec", "shift", "rotate",
        "mul/div", "bcd",
    };
    static constexpr const char *consumer_names[] = {
        "jcc-O", "jcc-B", "jcc-E", "jcc-BE", "jcc-S", "jcc-P", "jcc-L", "jcc-LE",
        "carry", "REP", "LOOP", "INTO", "LAHF", "materialize", "BCD",
    };

    fprintf(stderr,
            "\n=== x86 lazy-flags profile ===\n"
            "instructions=%llu virtual-blocks=%llu producers=%llu max-live-generations=%llu\n"
            "flag  produced      first-use    killed-unread  read-after-resolve  all-reads"
            "  cross-block\n",
            static_cast<unsigned long long>(p.instructions),
            static_cast<unsigned long long>(p.blocks),
            static_cast<unsigned long long>(p.generations),
            static_cast<unsigned long long>(p.max_live_generations));
    for (u32 n = 0; n < flag_profile_state::flag_count; n++)
        fprintf(stderr, "%-3s %12llu %12llu %14llu %19llu %10llu %12llu\n", flag_names[n],
                static_cast<unsigned long long>(p.produced[n]),
                static_cast<unsigned long long>(p.first_resolved[n]),
                static_cast<unsigned long long>(p.killed_unread[n]),
                static_cast<unsigned long long>(p.cached_reads[n]),
                static_cast<unsigned long long>(p.total_reads[n]),
                static_cast<unsigned long long>(p.cross_block_resolves[n]));

    u64 independent_resolves = 0;
    for (u64 value : p.first_resolved) independent_resolves += value;
    fprintf(stderr,
            "\npolicy simulation (resolved flag values; lower is better)\n"
            "per-flag: %llu\n"
            "two-record: reads=%llu forced=%llu in %llu events total=%llu\n"
            "one-record: reads=%llu forced=%llu in %llu events total=%llu\n",
            static_cast<unsigned long long>(independent_resolves),
            static_cast<unsigned long long>(p.two_read_resolves),
            static_cast<unsigned long long>(p.two_forced_resolves),
            static_cast<unsigned long long>(p.two_forced_events),
            static_cast<unsigned long long>(p.two_read_resolves + p.two_forced_resolves),
            static_cast<unsigned long long>(p.one_read_resolves),
            static_cast<unsigned long long>(p.one_forced_resolves),
            static_cast<unsigned long long>(p.one_forced_events),
            static_cast<unsigned long long>(p.one_read_resolves + p.one_forced_resolves));

    fprintf(stderr, "\nlive unresolved producer generations after writes:");
    for (u32 n = 0; n < 7; n++)
        if (p.live_generation_hist[n])
            fprintf(stderr, " %u=%llu", n,
                    static_cast<unsigned long long>(p.live_generation_hist[n]));
    fputc('\n', stderr);

    fprintf(stderr, "\nfirst-use instruction distance (0..15, then 16-31, powers of two):\n");
    for (u32 flag = 0; flag < flag_profile_state::flag_count; flag++) {
        fprintf(stderr, "%s:", flag_names[flag]);
        for (u32 bucket = 0; bucket < flag_profile_state::age_buckets; bucket++)
            if (p.first_use_age[flag][bucket])
                fprintf(stderr, " %u=%llu", bucket,
                        static_cast<unsigned long long>(p.first_use_age[flag][bucket]));
        fputc('\n', stderr);
    }

    fprintf(stderr, "\nproducer -> first consumer:\n");
    for (u32 producer = 0; producer < flag_profile_state::producer_count; producer++)
        for (u32 consumer = 0; consumer < flag_profile_state::consumer_count; consumer++)
            if (p.producer_consumer[producer][consumer])
                fprintf(stderr, "%-10s -> %-11s %llu\n", producer_names[producer],
                        consumer_names[consumer],
                        static_cast<unsigned long long>(p.producer_consumer[producer][consumer]));

    fprintf(stderr, "\nread masks:");
    for (u32 mask = 1; mask < 64; mask++)
        if (p.read_masks[mask])
            fprintf(stderr, " %02x=%llu", mask,
                    static_cast<unsigned long long>(p.read_masks[mask]));
    fprintf(stderr, "\nwrite masks:");
    for (u32 mask = 1; mask < 64; mask++)
        if (p.write_masks[mask])
            fprintf(stderr, " %02x=%llu", mask,
                    static_cast<unsigned long long>(p.write_masks[mask]));
    fputc('\n', stderr);
}


#endif
