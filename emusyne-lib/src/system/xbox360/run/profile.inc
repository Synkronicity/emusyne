void core::profile_begin() {
    if (profile_thread.joinable()) return;
    if (g_vcpu_sampling) g_vcpu_sampling(true);
    for (auto &p : profile_samples) p = {};
    for (u32 i = 0; i < 16; ++i) irq_hist_printed[i] = irq_hist[i].load(std::memory_order_relaxed);
    // Each thread's interrupts by vector from here (the profile's rates had divided every one since the machine
    // started by the profile's seconds: Red Dead's town showed ~8 times the interrupts it took).
    for (u32 t = 0; t < THREADS; ++t)
        for (u32 v = 0; v <= 32; ++v) irq_taken_printed[t][v] = irq_taken[t][v].load(std::memory_order_relaxed);
    profile_capture_ticks = xenos_gpu.cp.capture_ticks.load(std::memory_order_relaxed);
    for (u32 t = 0; t < THREADS; ++t) profile_waits[t] = waits_of(t);
    profile_capture_bytes = xenos_gpu.cp.capture_bytes.load(std::memory_order_relaxed);
    for (u32 k = 0; k < 8; ++k) profile_capture_parts[k] = xenos_gpu.cp.capture_part_ticks[k].load(std::memory_order_relaxed);
    {
        const auto &ti = xenos_gpu.cp.texture_counts();
        profile_keys = {ti.key_calls, ti.key_chunks, ti.key_ticks};
    }
    profile_write_wait = gpu_write_wait_ticks.load(std::memory_order_relaxed);
    profile_write = gpu_write_ticks.load(std::memory_order_relaxed);
    profile_renderer_wait = xenos_gpu.cp.renderer_ticks.load(std::memory_order_relaxed);
    xenos_gpu.cp.clear_wait_reasons();
    xenos_gpu.cp.print_interrupt_waits(0);
    profile_device = {device_runs.load(std::memory_order_relaxed), device_polls.load(std::memory_order_relaxed),
                      device_steps.load(std::memory_order_relaxed)};
    {
        const auto &s = ci.stats;
        profile_ci = {s.blocks_built, s.invalidated_blocks, s.contexts, s.misses, s.interp_exits, s.native_blocks,
                      s.native_queued, s.native_stale, s.native_window_maps, s.interpreted, s.io_specs_forgotten, s.io_specs_blocks, s.cover_pages};
        const auto l = PPC::host_mmu::counters();
        profile_layer = {l.faults, l.read_maps, l.write_maps, l.evictions, l.publishes, l.dispatch_faults, l.code_invalidates,
                         l.revoked_pages, l.log_protections, l.log_stores};
        if (xenos_gpu.cp.renderer.times)
            xenos_gpu.cp.renderer.times(xenos_gpu.cp.renderer.context, profile_renderer[0], profile_renderer[1], profile_renderer[2]);
        profile_tlb_precise = precise_tlb_changes;
        for (u32 k = 0; k < 3; ++k) profile_fold_gate[k] = fold_gate_counts[k].load(std::memory_order_relaxed);
        for (u32 t = 0; t < 8; ++t) {
            for (u32 k = 0; k < 4; ++k) profile_thread_calls[t * 6 + k] = ci.stats.calls_by_thread[t][k];
            profile_thread_calls[t * 6 + 4] = ci.stats.exits_by_thread[t];
            profile_thread_calls[t * 6 + 5] = ci.stats.switches_by_thread[t];
        }
        profile_tlb_events = {PPC::tlb_counts.commits.load(), PPC::tlb_counts.commits_of_victims.load(), PPC::tlb_counts.invalidations.load(),
                              PPC::tlb_counts.class_invalidations.load(), PPC::tlb_counts.commits_by_size[0].load(),
                              PPC::tlb_counts.commits_by_size[1].load(), PPC::tlb_counts.commits_by_size[2].load(),
                              PPC::tlb_counts.commits_by_size[3].load()};
        profile_generations = mapping_changes;
        profile_generation_causes = generation_causes;
        for (u32 k = 0; k < 3; ++k) {
            profile_hook_calls[k] = xenos_gpu.cp.renderer_calls[k].load(std::memory_order_relaxed);
            profile_hook_ticks[k] = xenos_gpu.cp.renderer_call_ticks[k].load(std::memory_order_relaxed);
        }
    }
    profile_began = std::chrono::steady_clock::now();
    profile_running.store(true, std::memory_order_release);
    profile_thread = std::thread([this] {
        const auto every = std::chrono::microseconds(profile_us);
        auto next = std::chrono::steady_clock::now() + every;
        const char *const line = test_env("XBOX360_TIMELINE");
        if (line) profile_line.reserve(400'000);
        const auto &r = xenos_gpu.cp.renderer;
        u64 done = 0;
        while (profile_running.load(std::memory_order_acquire)) {
            // (A sleep this short ends at the host's next timer tick, many samples then taken at once: no matter for the counts, but
            // the timeline's are taken on time, at the cost of a host thread.)
            if (line) while (std::chrono::steady_clock::now() < next) std::this_thread::yield();
            else std::this_thread::sleep_until(next);
            next += every;
            if (line && profile_line.size() < profile_line.capacity()) {
                line_sample &s = profile_line.emplace_back();
                s.ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - profile_began).count());
                for (u32 t = 0; t < 8; ++t) s.where[t] = static_cast<u8>(free_where[t == 7 ? GPUT : t].load(std::memory_order_relaxed));
                // (A held ring's poll that passes goes on with the ring's commands: at work then, not held.)
                if (s.where[7] == 14 && !xenos_gpu.cp.held()) s.where[7] = 12;
                if (s.where[7] == 3 && xenos_gpu.cp.held()) s.where[7] = 14;
                for (u32 t = 0; t < THREADS; ++t) s.pc[t] = std::atomic_ref<u32>(threads[t].profile_pc).load(std::memory_order_relaxed);
                s.flips = static_cast<u32>(perf_flips.load(std::memory_order_relaxed));
                s.frame = static_cast<u32>(frames);
                u64 busy = 0, jobs = 0, queue = 0;
                if (r.times) r.times(r.context, busy, jobs, queue);
                const u64 handed = xenos_gpu.cp.jobs_handed();
                if (!done && r.finished) done = handed > 64 ? handed - 64 : 0;
                while (r.finished && done < handed && r.finished(r.context, done + 1)) ++done;
                s.handed = static_cast<u32>(handed), s.recorded = static_cast<u32>(jobs), s.done = static_cast<u32>(done);
                s.busy_us = static_cast<u32>(busy / 1000);
            }
            for (u32 t = 0; t < (device_thread ? HOST_THREADS : THREADS); ++t) {
                const u32 where = std::min<u32>(free_where[t].load(std::memory_order_relaxed), 15);
                auto &p = profile_samples[t];
                ++p.states[where];
                if (where == 2 && t < THREADS) ++p.blocks[std::atomic_ref<u32>(threads[t].profile_pc).load(std::memory_order_relaxed)];
            }
        }
    });
    PPC::jit::exit_window(true);
    std::fprintf(stderr, "[xbox360 profile] sampling every %llu us from frame %llu\n", static_cast<unsigned long long>(profile_us),
                 static_cast<unsigned long long>(frames));
    std::fprintf(stderr, "[xbox360 profile] (a thread's blocks below are where its last stored pc stood at each sample, not the code running then: "
                         "time in code that stores none counts for the block before it; EL1_VCPU_SAMPLE=hz,dir with XBOX360_JIT_MAP samples the code itself)\n");
}

void core::profile_end() {
    PPC::jit::exit_window(false);
    profile_running.store(false, std::memory_order_release);
    profile_thread.join();
    if (g_vcpu_sampling) g_vcpu_sampling(false);
    // XBOX360_TIMELINE=path: the samples one by one (line_sample), for who runs and who waits within a picture.
    if (const char *line = test_env("XBOX360_TIMELINE"); line && !profile_line.empty())
        if (FILE *f = std::fopen(line, "wb")) {
            std::fwrite(profile_line.data(), sizeof(line_sample), profile_line.size(), f);
            std::fclose(f);
            std::fprintf(stderr, "[xbox360 profile] XBOX360_TIMELINE: %zu samples of %zu bytes\n", profile_line.size(), sizeof(line_sample));
        }
    // XBOX360_JIT_MAP=path: the JIT's native blocks as the profile ends (code, bytes, guest address),
    // for the host sampler's addresses.
    if (const char *map = test_env("XBOX360_JIT_MAP")) ci.dump_native_map(map);
    {
        u64 hz;
        hz = emu_rdtsc_hz();
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - profile_began).count();
        const u64 ticks = xenos_gpu.cp.capture_ticks.load(std::memory_order_relaxed) - profile_capture_ticks;
        if (!XENOS::CAPTURE_TIMES)
            std::fprintf(stderr, "[xbox360 profile] (the command processor's recording and its parts not timed: XENOS::CAPTURE_TIMES)\n");
        const u64 bytes = xenos_gpu.cp.capture_bytes.load(std::memory_order_relaxed) - profile_capture_bytes;
        std::fprintf(stderr, "[xbox360 profile] %.1f s: the command processor's recording %.1f ms a second, copying %.1f MB a second\n",
                     secs, 1000.0 * ticks / hz / secs, bytes / 1e6 / secs);
        // XBOX360_SPIN_CENSUS: the spin hints met, by address, each thread's a second.
        if (spin_census) {
            std::unordered_map<u64, std::array<u64, THREADS>> by_pc;
            for (u32 t = 0; t < THREADS; ++t)
                for (const auto &[pc, n] : spin_hits[t]) by_pc[pc][t] += n;
            std::vector<std::pair<u64, std::array<u64, THREADS>>> rows(by_pc.begin(), by_pc.end());
            const auto total = [](const std::array<u64, THREADS> &a) {
                u64 sum = 0;
                for (u64 n : a) sum += n;
                return sum;
            };
            std::sort(rows.begin(), rows.end(), [&](const auto &a, const auto &b) { return total(a.second) > total(b.second); });
            std::fprintf(stderr, "[xbox360 profile] spin hints met a second, by the address after them (threads 0-5), %zu addresses:\n", rows.size());
            for (size_t k = 0; k < rows.size() && k < 24; ++k) {
                std::fprintf(stderr, "[xbox360 profile]   %08llx:", static_cast<unsigned long long>(rows[k].first));
                for (u64 n : rows[k].second) std::fprintf(stderr, " %.0f", static_cast<double>(n) / secs);
                std::fprintf(stderr, "\n");
            }
        }
        // Each guest thread's waits a second over the profile (read without locks: a diagnostic).
        for (u32 t = 0; t < THREADS; ++t) {
            const auto now_of = waits_of(t);
            std::array<double, 11> d{};
            for (u32 k = 0; k < 11; ++k) d[k] = static_cast<double>(now_of[k] - profile_waits[t][k]) / secs;
            const double ms = 1000.0 / static_cast<double>(host_clock.counter_hz);
            std::fprintf(stderr, "[xbox360 profile]   thread %u a second: %.0f yields (NtYieldExecution), %.0f zero-length delays, %.0f yield sleeps (%.0f ms); "
                                 "%.0f GPU-wait parks (%.0f ms), %.0f poll parks (%.0f ms), %.0f waiting-loop parks (%.0f ms); %.0f ms with a spin hint\n",
                         t, d[0], d[1], d[2], d[3] * ms, d[4], d[5] * ms, d[6], d[7] * ms, d[8], d[9] * ms, d[10]);
        }
        std::array<double, 8> part{};
        for (u32 k = 0; k < 8; ++k)
            part[k] = 1000.0 * static_cast<double>(xenos_gpu.cp.capture_part_ticks[k].load(std::memory_order_relaxed) - profile_capture_parts[k]) / hz / secs;
        std::fprintf(stderr, "[xbox360 profile]   of it, ms a second: vertex buffers %.1f, textures %.1f, index buffers %.1f, resolves' destinations %.1f\n",
                     part[0], part[1], part[2], part[3]);
        std::fprintf(stderr, "[xbox360 profile]   set-up %.1f, constants %.1f, draws whole %.1f (the rest of them %.1f), resolves whole %.1f\n", part[4],
                     part[5], part[6], part[6] - part[0] - part[1], part[7]);
        {
            const auto &ti = xenos_gpu.cp.texture_counts();
            std::fprintf(stderr, "[xbox360 profile]   keys (textures' and vertex buffers'): %.0f a second, %.0f chunks, %.1f ms a second\n",
                         static_cast<double>(ti.key_calls - profile_keys[0]) / secs, static_cast<double>(ti.key_chunks - profile_keys[1]) / secs,
                         1000.0 * static_cast<double>(ti.key_ticks - profile_keys[2]) / hz / secs);
        }
        std::fprintf(stderr, "[xbox360 profile] GPU register writes: %.1f ms a second waiting for the GPU's lock, %.1f ms inside; "
                             "the renderer's hooks %.1f ms a second\n",
                     1000.0 * (gpu_write_wait_ticks.load(std::memory_order_relaxed) - profile_write_wait) / hz / secs,
                     1000.0 * (gpu_write_ticks.load(std::memory_order_relaxed) - profile_write) / hz / secs,
                     1000.0 * (xenos_gpu.cp.renderer_ticks.load(std::memory_order_relaxed) - profile_renderer_wait) / hz / secs);
        xenos_gpu.cp.print_wait_reasons(secs);
        xenos_gpu.cp.print_interrupt_waits(secs);
        for (u32 k = 0; k < 3; ++k) {
            static const char *const HOOK[3] = {"waits", "hand-overs", "writes after"};
            const u64 n = xenos_gpu.cp.renderer_calls[k].load(std::memory_order_relaxed);
            const u64 t = xenos_gpu.cp.renderer_call_ticks[k].load(std::memory_order_relaxed);
            const u64 wn = n - profile_hook_calls[k], wt = t - profile_hook_ticks[k];
            std::fprintf(stderr, "[xbox360 profile]   %s: %.0f a second, %.1f us each (since the start: %llu, %.1f us each)\n", HOOK[k],
                         wn / secs, wn ? 1e6 * wt / hz / wn : 0.0, static_cast<unsigned long long>(n), n ? 1e6 * t / hz / n : 0.0);
        }
        if (device_thread)
            std::fprintf(stderr, "[xbox360 profile] the device thread: %.0f runs of the ring a second, %.0f polls of a held ring, %.0f GPU steps\n",
                         (device_runs.load(std::memory_order_relaxed) - profile_device[0]) / secs,
                         (device_polls.load(std::memory_order_relaxed) - profile_device[1]) / secs,
                         (device_steps.load(std::memory_order_relaxed) - profile_device[2]) / secs);
        {
            const auto &s = ci.stats;
            const std::array<u64, 13> now = {s.blocks_built, s.invalidated_blocks, s.contexts, s.misses, s.interp_exits, s.native_blocks,
                                             s.native_queued, s.native_stale, s.native_window_maps, s.interpreted, s.io_specs_forgotten,
                                             s.io_specs_blocks, s.cover_pages};
            const auto d = [&](size_t i) { return static_cast<double>(now[i] - profile_ci[i]) / secs; };
            std::fprintf(stderr, "[xbox360 profile] the CI a second: %.0f blocks built, %.0f invalidated (%.0f by %.0f translation changes "
                                 "forgetting device specializations; %.0f pages for traces through a changed page), %.0f context switches, "
                                 "%.0f misses, %.0f exits to the interpreter (%.0f instructions interpreted); %u device-specialized pages\n",
                         d(0), d(1), d(11), d(10), d(12), d(2), d(3), d(4), d(9), ci.spec_ea_count.load(std::memory_order_relaxed));
            std::fprintf(stderr, "[xbox360 profile] the JIT a second: %.0f compiled, %.0f queued, %.0f stale, %.0f native faults mapping a page\n",
                         d(5), d(6), d(7), d(8));
            // Each thread's transitions out of native code a second: its calls into C by kind (counted
            // only with XBOX360_JIT_CENSUS), its exits to the interpreter, its context switches.
            for (u32 t = 0; t < THREADS; ++t) {
                const auto r = [&](u32 k, u64 v) { return static_cast<double>(v - profile_thread_calls[t * 6 + k]) / secs; };
                std::fprintf(stderr, "[xbox360 profile]   hardware thread %u a second: calls into C: device %.0f, time base %.0f, interpreter %.0f, "
                                     "host call %.0f; exits to the interpreter %.0f; context switches %.0f\n",
                             t, r(0, s.calls_by_thread[t][0]), r(1, s.calls_by_thread[t][1]), r(2, s.calls_by_thread[t][2]),
                             r(3, s.calls_by_thread[t][3]), r(4, s.exits_by_thread[t]), r(5, s.switches_by_thread[t]));
            }
            // Each thread's interrupts a second: the decrementer (the kernel's time slices), then each
            // external vector it took.
            for (u32 t = 0; t < THREADS; ++t) {
                char line[400];
                int at = std::snprintf(line, sizeof line, "[xbox360 profile]   hardware thread %u interrupts a second: decrementer %.0f;", t,
                                       static_cast<double>(irq_taken[t][32].load(std::memory_order_relaxed) - irq_taken_printed[t][32]) / secs);
                irq_taken_printed[t][32] = irq_taken[t][32].load(std::memory_order_relaxed);
                for (u32 v = 0; v < 32; ++v) {
                    const u64 now_v = irq_taken[t][v].load(std::memory_order_relaxed), n = now_v - irq_taken_printed[t][v];
                    irq_taken_printed[t][v] = now_v;
                    if (n && at > 0 && at < static_cast<int>(sizeof line) - 24)
                        at += std::snprintf(line + at, sizeof line - static_cast<size_t>(at), " %02x %.0f", v << 2, static_cast<double>(n) / secs);
                }
                std::fprintf(stderr, "%s\n", line);
            }
            if (ci.exit_census) ci.print_exit_census();
            const auto l = PPC::host_mmu::counters();
            const std::array<u64, 10> lnow = {l.faults, l.read_maps, l.write_maps, l.evictions, l.publishes, l.dispatch_faults, l.code_invalidates,
                                               l.revoked_pages, l.log_protections, l.log_stores};
            const auto e = [&](size_t i) { return static_cast<double>(lnow[i] - profile_layer[i]) / secs; };
            if (xenos_gpu.cp.renderer.times) {
                u64 busy = 0, jobs = 0, queue_wait = 0;
                xenos_gpu.cp.renderer.times(xenos_gpu.cp.renderer.context, busy, jobs, queue_wait);
                std::fprintf(stderr, "[xbox360 profile] the render worker: drawing %.0f ms a second, %.0f jobs a second; hand-overs waited for its queue %.0f ms a second\n",
                             (busy - profile_renderer[0]) / 1e6 / secs, (jobs - profile_renderer[1]) / secs, (queue_wait - profile_renderer[2]) / 1e6 / secs);
            }
            if (irq_latency) {
                std::array<u64, 16> d{};
                for (u32 i = 0; i < 16; ++i) d[i] = irq_hist[i].load(std::memory_order_relaxed) - irq_hist_printed[i], irq_hist_printed[i] += d[i];
                for (u32 asleep = 0; asleep < 2; ++asleep)
                    std::fprintf(stderr, "[xbox360 profile] interrupts taken (%s when raised) a second, under 5/10/25/50/100/250/1000 us, more: "
                                         "%.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f\n",
                                 asleep ? "asleep" : "awake", d[8 * asleep] / secs, d[8 * asleep + 1] / secs, d[8 * asleep + 2] / secs,
                                 d[8 * asleep + 3] / secs, d[8 * asleep + 4] / secs, d[8 * asleep + 5] / secs, d[8 * asleep + 6] / secs,
                                 d[8 * asleep + 7] / secs);
            }
            std::fprintf(stderr, "[xbox360 profile] translation changes a second: %.0f TLB entries page by page, %.0f new generations\n",
                         (precise_tlb_changes - profile_tlb_precise) / secs, (mapping_changes - profile_generations) / secs);
            {
                const std::array<u64, 8> now_tlb = {PPC::tlb_counts.commits.load(), PPC::tlb_counts.commits_of_victims.load(),
                                                    PPC::tlb_counts.invalidations.load(), PPC::tlb_counts.class_invalidations.load(),
                                                    PPC::tlb_counts.commits_by_size[0].load(), PPC::tlb_counts.commits_by_size[1].load(),
                                                    PPC::tlb_counts.commits_by_size[2].load(), PPC::tlb_counts.commits_by_size[3].load()};
                const auto t = [&](size_t i) { return static_cast<double>(now_tlb[i] - profile_tlb_events[i]) / secs; };
                std::fprintf(stderr, "[xbox360 profile] real mode's chains a second: %.0f with keys folded, %.0f not (HRMOR outside RAM's "
                                     "hashed and encrypted views), %.0f not (a TLB entry of VSID 0 held)\n",
                             (fold_gate_counts[0].load() - profile_fold_gate[0]) / secs, (fold_gate_counts[1].load() - profile_fold_gate[1]) / secs,
                             (fold_gate_counts[2].load() - profile_fold_gate[2]) / secs);
                std::fprintf(stderr, "[xbox360 profile] the TLB a second: %.0f commits (4 KB %.0f, 64 KB %.0f, 1 MB %.0f, 16 MB %.0f; of a page its "
                                     "victims still held %.0f), %.0f invalidations (%.0f of a whole class)\n",
                             t(0), t(4), t(5), t(6), t(7), t(1), t(2), t(3));
            }
            print_generation_causes(&profile_generation_causes, secs);
            std::fprintf(stderr, "[xbox360 profile] the memory layer a second: %.0f faults (%.0f read maps, %.0f write maps), %.0f contexts evicted, "
                                 "%.0f dispatch publishes, %.0f dispatch faults, %.0f code invalidations; %.0f context pages revoked; "
                                 "the RAM write log's %.0f protections, %.0f stores caught\n",
                         e(0), e(1), e(2), e(3), e(4), e(5), e(6), e(7), e(8), e(9));
        }
        const auto &ti = xenos_gpu.cp.texture_counts();
        std::fprintf(stderr, "[xbox360 profile] textures since the start: %llu hashed, %llu kept by the RAM write log, %llu it missed; "
                             "vertex buffers %llu hashed, %llu kept by the log, %zu held by the renderer (%.1f MB); draws' fetched index ranges %llu scanned, "
                             "%llu kept by the log\n",
                     static_cast<unsigned long long>(ti.hashed), static_cast<unsigned long long>(ti.log_kept),
                     static_cast<unsigned long long>(ti.log_missed), static_cast<unsigned long long>(ti.buffers_hashed),
                     static_cast<unsigned long long>(ti.buffers_kept), ti.held_buffers.size(), ti.held_buffer_bytes / 1048576.0,
                     static_cast<unsigned long long>(ti.extents_scanned), static_cast<unsigned long long>(ti.extents_kept));
    }
    // free_where's values: thread 0's timeline is 4 (advancing the machine's events), 10 (the GPU's
    // owed steps), 11 (audio) and 5 (collecting, then waiting for the next event).
    static const char *const STATES[16] = {"none", "turn", "guest", "waiting", "timeline events", "timeline collect+wait",
                                           "compiling", "interrupts", "interrupts'", "its core's other thread's turn", "timeline GPU steps", "timeline audio",
                                           "command processor", "GPU steps", "held ring's poll", "15"};
    std::vector<std::pair<u64, u32>> hottest; // (samples, block) over all threads
    std::unordered_map<u32, u64> all;
    // The hypervisor's share: its code is the only code whose address's low word is below 1 MB (its
    // image at RAM 0-0x40000, run at key 0 or through a keyed view, 0x4_0002_27xx; the kernel, XAM and
    // titles are at 0x80000000 and up).
    constexpr u32 HV_TOP = 0x100000;
    u64 hv_all = 0, guest_all = 0;
    double hv_cores = 0;
    for (u32 t = 0; t < HOST_THREADS; ++t) {
        const auto &p = profile_samples[t];
        u64 total = 0;
        for (u64 n : p.states) total += n;
        if (!total) continue;
        if (t == HELPER || t == COMPILER) continue;
        // Microsoft's numbering: hardware thread t of core t/2.
        if (t == DEVICE) std::fprintf(stderr, "[xbox360 profile] the device thread: %llu samples:", static_cast<unsigned long long>(total));
        else if (t == GPUT) std::fprintf(stderr, "[xbox360 profile] the command processor's thread: %llu samples:", static_cast<unsigned long long>(total));
        else std::fprintf(stderr, "[xbox360 profile] hardware thread %u (core %u): %llu samples:", t, t / 2, static_cast<unsigned long long>(total));
        for (u32 s = 0; s < 16; ++s)
            if (p.states[s]) std::fprintf(stderr, " %s %.1f%%", STATES[s], 100.0 * p.states[s] / total);
        std::fprintf(stderr, "\n");
        if (t != DEVICE && p.states[2]) {
            u64 hv = 0;
            for (const auto &[pc, n] : p.blocks)
                if (pc < HV_TOP) hv += n;
            std::fprintf(stderr, "[xbox360 profile]   the hypervisor: %.1f%% of its guest samples, %.1f%% of its time\n",
                         100.0 * hv / p.states[2], 100.0 * hv / total);
            hv_all += hv;
            guest_all += p.states[2];
            hv_cores += static_cast<double>(hv) / static_cast<double>(total);
        }
        std::vector<std::pair<u64, u32>> blocks;
        for (const auto &[pc, n] : p.blocks) {
            blocks.push_back({n, pc});
            all[pc] += n;
        }
        std::sort(blocks.rbegin(), blocks.rend());
        // XBOX360_GUEST_PROFILE_TOP=n: as many of them (40), to be summed by function outside.
        static const size_t top = test_env("XBOX360_GUEST_PROFILE_TOP") ? std::strtoull(test_env("XBOX360_GUEST_PROFILE_TOP"), nullptr, 0) : 40;
        for (size_t i = 0; i < blocks.size() && i < top; ++i)
            std::fprintf(stderr, top > 40 ? "[xbox360 profile]   %08x %8.4f%%\n" : "[xbox360 profile]   %08x %6.2f%%\n", blocks[i].second, 100.0 * blocks[i].first / total);
    }
    if (guest_all)
        std::fprintf(stderr, "[xbox360 profile] the hypervisor: %.1f%% of the guest's samples over every thread, %.2f host cores' worth\n",
                     100.0 * hv_all / guest_all, hv_cores);
    for (const auto &[pc, n] : all) hottest.push_back({n, pc});
    std::sort(hottest.rbegin(), hottest.rend());
    // The code round the hottest blocks: 1 KB before each (where its function starts, usually) and
    // 256 bytes after, as the CPU fetches it now.
    if (const char *folder = test_env("XBOX360_GUEST_PROFILE_CODE"))
        for (size_t i = 0; i < hottest.size() && i < 24; ++i) {
            // Where the 1 KB before it does not translate (a page not in the TLB now), from its
            // own 4 KB page's start.
            const u32 pc = hottest[i].second & ~3u, to = pc + 256;
            u32 from = pc - 1024;
            std::vector<u8> bytes;
            for (u32 ea = from; ea < to; ea += 4) {
                const translation tr = translate(ea, access::fetch);
                if (tr.what != translation::kind::ram || tr.physical + 4 > RAM_SIZE) {
                    if (ea >= pc || from == std::max(pc - 1024, pc & ~0xfffu)) break;
                    from = std::max(pc - 1024, pc & ~0xfffu);
                    bytes.clear();
                    ea = from - 4;
                    continue;
                }
                bytes.insert(bytes.end(), ram + tr.physical, ram + tr.physical + 4);
            }
            if (bytes.size() < to - from) continue;
            char path[512];
            std::snprintf(path, sizeof path, "%s/%08x.bin", folder, from);
            if (FILE *f = std::fopen(path, "wb")) {
                std::fwrite(bytes.data(), 1, bytes.size(), f);
                std::fclose(f);
            }
        }
}
