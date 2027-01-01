void core::profile_start() {
    // On the host (at EL1 the machine cannot start a thread, nor free what the sampler allocates).
    host_call(+[](void *self) {
        static_cast<core *>(self)->profile_begin();
        return 0;
    }, this);
}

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
