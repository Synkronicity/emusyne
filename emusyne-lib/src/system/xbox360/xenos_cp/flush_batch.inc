bool core::flush_batch(u32 why) {
    if (commands.empty()) return true;
    // XBOX360_FLUSH_CENSUS: batches handed over by why, and those ending on a draw (the renderer's pass open at its
    // end, broken there): a line each 3,000.
    static const bool flush_census = test_env("XBOX360_FLUSH_CENSUS") != nullptr;
    if (flush_census) {
        static std::array<u64, 8> count{}, open{};
        static u64 total = 0;
        ++count[why & 7];
        if (commands.size() && commands.back().what == render_command::kind::draw) ++open[why & 7];
        if (++total % 3000 == 0) {
            static const char *names[8] = {"other", "a release of kept resolves", "a settle", "a memory write after the renderer",
                                           "query writes at the ring's end", "resolves or exports held", "an interrupt", "a hand-over"};
            std::fprintf(stderr, "[xenos flush census] last 3000 batches by why (ending on a draw):");
            for (u32 k = 0; k < 8; ++k)
                if (count[k]) std::fprintf(stderr, " %s %llu (%llu)", names[k], (unsigned long long)count[k], (unsigned long long)open[k]);
            std::fprintf(stderr, "\n");
            count.fill(0), open.fill(0);
        }
    }
    u64 f0, f1;
    f0 = emu_rdtsc();
    const bool writes_ram = batch_writes_ram();
    u8 sync_kind = 0;
    for (auto c = commands.rbegin(); c != commands.rend() && !sync_kind; ++c)
        sync_kind = c->what == render_command::kind::resolve && !c->keep ? 1 : c->what == render_command::kind::memory_export && !c->keep ? 2 : 0;
    u8 kind = 0;
    if (writes_ram)
        for (size_t n = commands.size(); !kind; --n) {
            if (!commands.queries.empty() && commands.queries.back().before >= n) kind = 3;
            if (kind || !n) break;
            const render_command &c = commands[n - 1];
            kind = c.what == render_command::kind::resolve && !c.keep ? 1 : c.what == render_command::kind::memory_export && !c.keep ? 2 : 0;
        }
    pending_job = renderer.flush(renderer.context, commands);
    handed_job = std::max(handed_job, pending_job);
    if (writes_ram) ram_job = data_job = pending_job, ram_job_kind = data_job_kind = kind;
    if (sync_kind) sync_job = pending_job, sync_job_kind = sync_kind;
    f1 = emu_rdtsc();
    renderer_ticks.fetch_add(f1 - f0, std::memory_order_relaxed);
    renderer_calls[1].fetch_add(1, std::memory_order_relaxed);
    renderer_call_ticks[1].fetch_add(f1 - f0, std::memory_order_relaxed);
    commands.clear();
    batch_resolves = false;
    if (zpd_unhanded)
        for (auto w = zpd_waiting.rbegin(); w != zpd_waiting.rend() && !w->job; ++w) w->job = pending_job;
    zpd_unhanded = false;
    for (auto w = late_writes.rbegin(); w != late_writes.rend() && !w->job; ++w) w->job = pending_job;
    resolves_held = 0;
    return true;
}
