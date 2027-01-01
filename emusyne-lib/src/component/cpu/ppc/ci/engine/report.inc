void engine::print_stats() const {
    const counters &s = stats;
    if (const u64 charged = device_charges.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[ppc-ci] free running: %llu device accesses through the machine charged %u cycles each (inline ones too, uncounted here)\n",
                     static_cast<unsigned long long>(charged), device_cycles);
    {
        static const char *const names[16] = {"none", "miss", "budget", "interp", "pc64", "stale", "hot", "guard", "ee", "event", "mode", "yield"};
        u64 all = 0;
        for (const u64 n : s.chains_ended) all += n;
        std::fprintf(stderr, "[ppc-ci] chains ended, every way into C: %llu:", static_cast<unsigned long long>(all));
        for (u32 i = 0; i < 12; ++i)
            if (s.chains_ended[i]) std::fprintf(stderr, " %s %llu", names[i], static_cast<unsigned long long>(s.chains_ended[i]));
        std::fprintf(stderr, "; went on in place:");
        for (u32 i = 0; i < 12; ++i)
            if (s.went_on[i]) std::fprintf(stderr, " %s %llu", names[i], static_cast<unsigned long long>(s.went_on[i]));
        std::fprintf(stderr, "\n");
    }
    std::fprintf(stderr,
                 "[ppc-ci] blocks %llu (cells %llu, interpreter cells %llu), chain instructions %llu, interpreted %llu; "
                 "exits: miss %llu budget %llu interp %llu pc64 %llu; invalidated %llu; context switches %llu; "
                 "window maps %llu, slow accesses %llu, rebuilt for devices %llu\n",
                 static_cast<unsigned long long>(s.blocks_built), static_cast<unsigned long long>(s.cells_built),
                 static_cast<unsigned long long>(s.interp_cells), static_cast<unsigned long long>(s.chain_instructions),
                 static_cast<unsigned long long>(s.interpreted), static_cast<unsigned long long>(s.misses),
                 static_cast<unsigned long long>(s.budget_exits), static_cast<unsigned long long>(s.interp_exits),
                 static_cast<unsigned long long>(s.pc64_exits), static_cast<unsigned long long>(s.invalidated_blocks),
                 static_cast<unsigned long long>(s.contexts), static_cast<unsigned long long>(s.window_maps),
                 static_cast<unsigned long long>(s.slow_accesses), static_cast<unsigned long long>(s.io_rebuilds));
    if (code_looks)
        std::fprintf(stderr, "[ppc-ci] native code against RAM: %llu looks, %llu words, %llu blocks found old at two looks running; %llu times one whose trace was planned over a word that differs now, its code ending before it\n", static_cast<unsigned long long>(code_looks),
                     static_cast<unsigned long long>(code_words), static_cast<unsigned long long>(code_old), static_cast<unsigned long long>(code_planned));
    std::fprintf(stderr, "[ppc-ci] pages' code dropped (their blocks), by why: icbi %llu (%llu), RAM written %llu (%llu), traces through a dropped page %llu (%llu), "
                         "device cells forgotten %llu (%llu), a block rebuilt for a device %llu (%llu), a mapping gone %llu (%llu)\n",
                 static_cast<unsigned long long>(s.gone_pages[0]), static_cast<unsigned long long>(s.gone_blocks[0]), static_cast<unsigned long long>(s.gone_pages[1]),
                 static_cast<unsigned long long>(s.gone_blocks[1]), static_cast<unsigned long long>(s.gone_pages[2]), static_cast<unsigned long long>(s.gone_blocks[2]),
                 static_cast<unsigned long long>(s.gone_pages[3]), static_cast<unsigned long long>(s.gone_blocks[3]), static_cast<unsigned long long>(s.gone_pages[4]),
                 static_cast<unsigned long long>(s.gone_blocks[4]), static_cast<unsigned long long>(s.gone_pages[5]), static_cast<unsigned long long>(s.gone_blocks[5]));
    std::fprintf(stderr, "[ppc-ci] compiles: %llu queued, %llu hot blocks waited for a queued trace, at most %llu queued at once; "
                         "%llu hot exits taken up again (made outside the loop)\n",
                 static_cast<unsigned long long>(s.native_queued), static_cast<unsigned long long>(s.covered_waits),
                 static_cast<unsigned long long>(s.most_queued), static_cast<unsigned long long>(s.hot_rearmed));
    std::fprintf(stderr, "[ppc-ci] pages traces run on into: %llu lost or changed their mapping (%llu blocks run on into them; all those of %llu pages dropped for it), %llu found changed at a compile\n",
                 static_cast<unsigned long long>(s.mappings_gone), static_cast<unsigned long long>(s.mapping_traces), static_cast<unsigned long long>(s.mapping_pages), static_cast<unsigned long long>(s.mappings_missed));
    std::fprintf(stderr, "[ppc-ci] chain ends: %llu kicks, %llu leave_soon, %llu yield exits, %llu event exits; %llu runs (%.0f instructions "
                         "given each), %llu returned with budget left\n",
                 static_cast<unsigned long long>(s.kicks_called), static_cast<unsigned long long>(s.leave_soon_called),
                 static_cast<unsigned long long>(s.yield_exits), static_cast<unsigned long long>(s.event_exits),
                 static_cast<unsigned long long>(s.runs), s.runs ? static_cast<double>(s.run_budget) / static_cast<double>(s.runs) : 0.0,
                 static_cast<unsigned long long>(s.runs_with_budget_left));
    std::vector<std::pair<u64, u64>> pages(s.slow_pages.begin(), s.slow_pages.end());
    std::sort(pages.begin(), pages.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    std::fprintf(stderr, "[ppc-ci] key folding: %llu keyed blocks built, %llu chains entered at a folded PC", static_cast<unsigned long long>(s.keyed_blocks),
                 static_cast<unsigned long long>(s.folded_entries));
    if (key_stats)
        std::fprintf(stderr, "; %llu entries under another key than a block's first, in %llu blocks (XBOX360_KEY_STATS)",
                     static_cast<unsigned long long>(g_key_entries.load()), static_cast<unsigned long long>(g_key_blocks.load()));
    std::fprintf(stderr, "\n");
    std::fprintf(stderr, "[ppc-ci] empty aperture slots: %llu whose block was there already, %llu built, %llu of these not published; %llu outside RAM, "
                         "stepped\n",
                 static_cast<unsigned long long>(s.misses_found), static_cast<unsigned long long>(s.misses_built),
                 static_cast<unsigned long long>(s.misses_unpublished), static_cast<unsigned long long>(s.misses_stepped));
    std::fprintf(stderr, "[ppc-ci] slow accesses: above 4 GB %llu, refused %llu; by page:\n",
                 static_cast<unsigned long long>(s.slow_outside), static_cast<unsigned long long>(s.slow_refused));
    for (size_t i = 0; i < pages.size() && i < 12; ++i)
        std::fprintf(stderr, "[ppc-ci]   %s %016llx %llu\n", (pages[i].first >> 63) ? "write" : "read ",
                     static_cast<unsigned long long>((pages[i].first & ~(3ull << 62)) | (((pages[i].first >> 62) & 1) << 63)),
                     static_cast<unsigned long long>(pages[i].second));
    if (!jit) return;
    std::fprintf(stderr, "[ppc-jit] blocks built at their first run on the thread that runs them: %llu in %.1f ms (%.1f us each); every compile %.1f ms\n",
                 static_cast<unsigned long long>(stats.blocks_built), static_cast<double>(build_ns.load()) / 1e6,
                 stats.blocks_built ? static_cast<double>(build_ns.load()) / 1e3 / static_cast<double>(stats.blocks_built) : 0.0, static_cast<double>(compile_ns.load()) / 1e6);
    std::fprintf(stderr, "[ppc-jit] native blocks %llu (instructions %llu), refused %llu; queued %llu, stale %llu, "
                         "published at hot exits %llu; faults: maps %llu, left %llu, taken at the site %llu; side tails found %llu, compiled %llu\n",
                 static_cast<unsigned long long>(s.native_blocks), static_cast<unsigned long long>(s.native_instructions_compiled),
                 static_cast<unsigned long long>(s.native_refused), static_cast<unsigned long long>(s.native_queued),
                 static_cast<unsigned long long>(s.native_stale), static_cast<unsigned long long>(s.native_published),
                 static_cast<unsigned long long>(s.native_window_maps), static_cast<unsigned long long>(s.native_slow),
                 static_cast<unsigned long long>(s.native_faults_taken),
                 static_cast<unsigned long long>(s.side_tails), static_cast<unsigned long long>(jit::side_tails_compiled.load()));
    std::vector<std::pair<std::string, u64>> ends(s.native_ends.begin(), s.native_ends.end());
    std::sort(ends.begin(), ends.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    std::fprintf(stderr, "[ppc-jit] spin hints that handed the core to its other thread %llu\n", static_cast<unsigned long long>(s.yield_exits));
    std::fprintf(stderr, "[ppc-jit] guard exits %llu, event exits %llu (at back edges %llu); chains entered in the FP-off context %llu, VEC-off %llu, both %llu; with FPSCR[RN] not nearest %llu\n",
                 static_cast<unsigned long long>(s.guard_exits), static_cast<unsigned long long>(s.event_exits),
                 static_cast<unsigned long long>(s.back_edge_events),
                 static_cast<unsigned long long>(s.context_entries[1]),
                 static_cast<unsigned long long>(s.context_entries[2]), static_cast<unsigned long long>(s.context_entries[3]),
                 static_cast<unsigned long long>(s.rn_entries));
    if (s.forced_slow) std::fprintf(stderr, "[ppc-jit] rule 4's test: %llu native faults sent the slow way\n", static_cast<unsigned long long>(s.forced_slow));
    if (s.armed_kicks || s.exit_context_kicks || s.handed_exits) {
        const double us = s.armed_kicks ? 1e6 / static_cast<double>(host_tick_hz()) / static_cast<double>(s.armed_kicks) : 0;
        std::fprintf(stderr, "[ppc-jit] kicks in a chain: %llu to the exit context, %llu arming pages (%.2f us disarming on average); the exit context given by a call: %llu\n",
                     static_cast<unsigned long long>(s.exit_context_kicks), static_cast<unsigned long long>(s.armed_kicks),
                     static_cast<double>(s.disarm_ticks) * us, static_cast<unsigned long long>(s.handed_exits));
    }
    if (s.unit_traps) std::fprintf(stderr, "[ppc-jit] units' guards inside blocks, their interrupts raised there: %llu\n", static_cast<unsigned long long>(s.unit_traps));
    std::fprintf(stderr, "[ppc-jit] guard exits where: MSR[FP] clear %llu, FPSCR[RN] not nearest %llu, FPSCR[NI] %llu, MSR[VEC] clear %llu, VSCR[NJ] clear %llu\n",
                 static_cast<unsigned long long>(s.guard_why[0]), static_cast<unsigned long long>(s.guard_why[1]),
                 static_cast<unsigned long long>(s.guard_why[2]), static_cast<unsigned long long>(s.guard_why[3]),
                 static_cast<unsigned long long>(s.guard_why[4]));
    u64 reused = 0, freed = 0;
    jit::pool_counts(reused, freed);
    size_t waiting = 0;
    for (const auto &[page, keys] : pending_links) waiting += keys.size();
    std::fprintf(stderr, "[ppc-jit] hard links made %llu, waiting %zu; into other pages made %llu, cut %llu; the CI's links %llu\n",
                 static_cast<unsigned long long>(links_made), waiting, static_cast<unsigned long long>(far_links_made),
                 static_cast<unsigned long long>(far_links_cut), static_cast<unsigned long long>(ci_links));
    {
        std::unordered_set<u32> different;
        u64 traces = 0, instructions = 0, bytes = 0;
        for (const auto &[code, nb] : by_code) {
            if (nb->first) continue;
            ++traces, instructions += nb->n, bytes += nb->code_bytes;
            for (const auto &sg : nb->segments)
                for (u32 i = 0; i < sg.n; ++i) different.insert(sg.physical + 4 * i);
        }
        if (s.regions) {
            std::fprintf(stderr, "[ppc-jit] looking for regions, on the guest's threads under the engine's lock: %llu times, %.1f us each, the longest %.0f us; for traces %.1f us; "
                                 "made from a function's start for a place past it: %llu; places in a region already: %llu; regions without the place they were made for: %llu; cut by the limits %llu, %llu blocks left out\n",
                         static_cast<unsigned long long>(s.region_looks), static_cast<double>(s.region_look_ns) / 1e3 / static_cast<double>(std::max<u64>(s.region_looks, 1)),
                         static_cast<double>(s.region_look_most) / 1e3, static_cast<double>(s.trace_look_ns) / 1e3 / static_cast<double>(std::max<u64>(s.region_looks, 1)),
                         static_cast<unsigned long long>(s.region_from_start), static_cast<unsigned long long>(s.region_had), static_cast<unsigned long long>(regions_past.load()),
                         static_cast<unsigned long long>(regions_cut.load()), static_cast<unsigned long long>(regions_left_out.load()));
            std::fprintf(stderr, "[ppc-jit] regions made %llu, %.1f blocks and %.0f instructions each, %llu ways in where calls return; %llu refused, their traces instead\n", static_cast<unsigned long long>(s.regions),
                         static_cast<double>(s.region_blocks) / static_cast<double>(s.regions), static_cast<double>(s.region_instructions) / static_cast<double>(s.regions), static_cast<unsigned long long>(s.region_ways_in),
                         static_cast<unsigned long long>(regions_refused.load(std::memory_order_relaxed)));
        }
        std::fprintf(stderr, "[ppc-jit] traces there now: %llu of %llu instructions, %zu different ones, %llu bytes of code\n",
                     static_cast<unsigned long long>(traces), static_cast<unsigned long long>(instructions), different.size(), static_cast<unsigned long long>(bytes));
    }
    std::fprintf(stderr, "[ppc-jit] code memory: blocks freed %llu, allocations reused %llu\n",
                 static_cast<unsigned long long>(freed), static_cast<unsigned long long>(reused));
        if (jit::note_checks[0] | jit::note_checks[1] | jit::note_checks[2])
            std::fprintf(stderr, "[ppc-jit] returns by notes checked: %llu to the aperture's code, %llu not linked, %llu to other native code (the last at %08llx: %llx, the aperture's %llx), %llu where the aperture has none now\n",
                         static_cast<unsigned long long>(jit::note_checks[0]), static_cast<unsigned long long>(jit::note_checks[1]), static_cast<unsigned long long>(jit::note_checks[2]),
                         static_cast<unsigned long long>(jit::note_checks[3]), static_cast<unsigned long long>(jit::note_checks[4]), static_cast<unsigned long long>(jit::note_checks[5]),
                         static_cast<unsigned long long>(jit::note_checks[6]));
    std::fprintf(stderr, "[ppc-jit] native code stopped before:");
    for (size_t i = 0; i < ends.size() && i < 24; ++i)
        std::fprintf(stderr, " %s %llu", ends[i].first.c_str(), static_cast<unsigned long long>(ends[i].second));
    std::fprintf(stderr, "\n");    if (!census) return;
    // The census: what ran natively, and where native code that ran ended, by its executions (the
    // blocks alive now: those invalidated took their counts with them).
    std::unordered_map<std::string, u64> weighted;
    u64 entries = 0, branch_ends = 0;
    for (const auto &[code, nb] : by_code) {
        entries += nb->executions;
        if (!nb->end_op) {
            branch_ends += nb->executions;
            continue;
        }
        const op_entry *e = decode(nb->end_op);
        weighted[e ? e->name : "(unknown)"] += nb->executions;
    }
    std::vector<std::pair<std::string, u64>> hot(weighted.begin(), weighted.end());
    std::sort(hot.begin(), hot.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    std::fprintf(stderr, "[ppc-jit census] native %llu of %llu chain instructions (%.1f%%); native entries %llu, %llu ending at their branch\n",
                 static_cast<unsigned long long>(s.native_run), static_cast<unsigned long long>(s.chain_instructions),
                 s.chain_instructions ? 100.0 * static_cast<double>(s.native_run) / static_cast<double>(s.chain_instructions) : 0.0,
                 static_cast<unsigned long long>(entries), static_cast<unsigned long long>(branch_ends));
    // How much of it runs in 64-bit mode (MSR[SF]), where each access folds an address above 4 GB
    // into the window's unmapped half: by entries times instructions.
    u64 weight_all = 0, weight_sf = 0;
    for (const auto &[code, nb] : by_code) {
        weight_all += nb->executions * nb->n;
        if (nb->sf) weight_sf += nb->executions * nb->n;
    }
    std::fprintf(stderr, "[ppc-jit census] 64-bit mode: %.1f%% of native entries by their instructions\n",
                 weight_all ? 100.0 * static_cast<double>(weight_sf) / static_cast<double>(weight_all) : 0.0);
    std::vector<const jit::native_block *> top;
    for (const auto &[code, nb] : by_code) top.push_back(nb);
    std::sort(top.begin(), top.end(), [](const auto *a, const auto *b) { return a->executions > b->executions; });
    std::fprintf(stderr, "[ppc-jit census] hottest native blocks (address, physical, instructions, entries):");
    for (size_t i = 0; i < top.size() && i < 16; ++i)
        std::fprintf(stderr, " %08llx/%08x/%u/%llu", static_cast<unsigned long long>(top[i]->ea), top[i]->physical, top[i]->n,
                     static_cast<unsigned long long>(top[i]->executions));
    std::fprintf(stderr, "\n");
    // What native code calls C for, by its blocks' entries (a loop's rounds not counted).
    std::map<std::string, u64> called;
    for (const auto &[code, nb] : by_code)
        for (u32 op : nb->calls) {
            const op_entry *e = decode(op);
            called[e ? e->name : "(unknown)"] += nb->executions;
        }
    // The same as they ran (loop rounds included), each call's own count.
    std::map<std::string, u64> ran;
    for (const auto &[code, nb] : by_code)
        for (size_t i = 0; i < nb->calls.size() && i < nb->call_slots.size(); ++i)
            if (nb->call_slots[i] != ~0u) {
                const op_entry *e = decode(nb->calls[i]);
                ran[e ? e->name : "(unknown)"] += jit::call_site_counts[nb->call_slots[i]];
            }
    {
        std::vector<std::pair<std::string, u64>> r(ran.begin(), ran.end());
        std::sort(r.begin(), r.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::fprintf(stderr, "[ppc-jit census] native code's calls to C as they ran:");
        for (size_t i = 0; i < r.size() && i < 24 && r[i].second; ++i)
            std::fprintf(stderr, " %s %llu", r[i].first.c_str(), static_cast<unsigned long long>(r[i].second));
        std::fprintf(stderr, "\n");
    }
    std::vector<std::pair<std::string, u64>> calls(called.begin(), called.end());
    std::sort(calls.begin(), calls.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    // The device accesses native code does itself (io_spec), by its blocks' entries.
    {
        u64 spec_entries = 0, blocks_with = 0;
        for (const auto &[code, nb] : by_code)
            if (nb->specialized) spec_entries += nb->executions * nb->specialized, ++blocks_with;
        std::fprintf(stderr, "[ppc-jit census] specialized device cells: %llu resolved in traces, their pages dropped at %llu translation changes; in %llu blocks, %llu by entries\n",
                     static_cast<unsigned long long>(s.io_specs_made), static_cast<unsigned long long>(s.io_specs_forgotten),
                     static_cast<unsigned long long>(blocks_with), static_cast<unsigned long long>(spec_entries));
    }
    // How native code's conditional branches decide, by its blocks' entries.
    u64 on_flags = 0, on_bit = 0, on_reg = 0;
    for (const auto &[code, nb] : by_code) {
        on_flags += nb->executions * nb->flag_branches;
        on_bit += nb->executions * nb->bit_branches;
        on_reg += nb->executions * nb->reg_branches;
    }
    if (const u64 all = on_flags + on_bit + on_reg)
        std::fprintf(stderr, "[ppc-jit census] conditional branches by entries: on NZCV %.1f%%, on a CR bit (tbz/tbnz) %.1f%%, on a register %.1f%%\n",
                     100.0 * static_cast<double>(on_flags) / static_cast<double>(all), 100.0 * static_cast<double>(on_bit) / static_cast<double>(all),
                     100.0 * static_cast<double>(on_reg) / static_cast<double>(all));
    std::fprintf(stderr, "[ppc-jit census] native code's calls to C, by its blocks' entries:");
    for (size_t i = 0; i < calls.size() && i < 24; ++i)
        std::fprintf(stderr, " %s %llu", calls[i].first.c_str(), static_cast<unsigned long long>(calls[i].second));
    std::fprintf(stderr, "\n");
    std::fprintf(stderr, "[ppc-jit census] native code ended before, by executions:");
    for (size_t i = 0; i < hot.size() && i < 24; ++i)
        std::fprintf(stderr, " %s %llu", hot[i].first.c_str(), static_cast<unsigned long long>(hot[i].second));
    std::fprintf(stderr, "\n");
    // Native code's calls into C as they ran (loop rounds included): divide by the run's guest
    // seconds and frames for the rate (the owner's bound: a few thousand a second).
    std::fprintf(stderr, "[ppc-jit census] native calls into C: device %llu, time base %llu, interpreter %llu, host call %llu\n",
                 static_cast<unsigned long long>(s.native_calls[0]), static_cast<unsigned long long>(s.native_calls[1]),
                 static_cast<unsigned long long>(s.native_calls[2]), static_cast<unsigned long long>(s.native_calls[3]));
    // Each piece of guest state's reads and writes in native code, by each block's entries plus its
    // loop's rounds (each round runs the whole trace again), the hottest first: what pinning it in
    // a host register would save (and how much of all native traffic it is).
    {
        using namespace jit::use_key;
        std::vector<u64> rd(COUNT), wr(COUNT);
        u64 rounds = 0;
        for (const auto &[code, nb] : by_code) {
            rounds += nb->rounds;
            const u64 weight = nb->executions + nb->rounds;
            for (u32 k = 0; k < COUNT && k < nb->use_r.size(); ++k) rd[k] += weight * nb->use_r[k], wr[k] += weight * nb->use_w[k];
        }
        u64 all = 0;
        std::vector<u32> keys(COUNT);
        for (u32 k = 0; k < COUNT; ++k) keys[k] = k, all += rd[k] + wr[k];
        std::sort(keys.begin(), keys.end(), [&](u32 x, u32 y) { return rd[x] + wr[x] > rd[y] + wr[y]; });
        const auto name = [](u32 k) {
            char b[8];
            if (k < VR) std::snprintf(b, sizeof b, "r%u", k);
            else if (k < FPR) std::snprintf(b, sizeof b, "v%u", k - VR);
            else if (k < CR) std::snprintf(b, sizeof b, "f%u", k - FPR);
            else if (k < LR) std::snprintf(b, sizeof b, "cr%u", k - CR);
            else std::snprintf(b, sizeof b, "%s", k == LR ? "lr" : k == CTR ? "ctr" : "xer");
            return std::string(b);
        };
        std::fprintf(stderr, "[ppc-jit census] loop rounds %llu; guest state uses by entries and rounds (reads/writes, share of all):",
                     static_cast<unsigned long long>(rounds));
        for (u32 i = 0; i < 24 && i < COUNT && rd[keys[i]] + wr[keys[i]]; ++i)
            std::fprintf(stderr, " %s %llu/%llu %.1f%%", name(keys[i]).c_str(), static_cast<unsigned long long>(rd[keys[i]]),
                         static_cast<unsigned long long>(wr[keys[i]]),
                         all ? 100.0 * static_cast<double>(rd[keys[i]] + wr[keys[i]]) / static_cast<double>(all) : 0.0);
        std::fprintf(stderr, "\n");
    }
}
