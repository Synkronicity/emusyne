void xenos_renderer::close_pack() {
    const auto drop_interp_cache = [&] {
        save_interp_cache();
        if (interp_cache) vkDestroyPipelineCache(device, std::exchange(interp_cache, VK_NULL_HANDLE), nullptr);
    };
    if (!pack) {
        drop_interp_cache();
        if (pipeline_cache) vkDestroyPipelineCache(device, pipeline_cache, nullptr);
        pipeline_cache = VK_NULL_HANDLE;
        return;
    }
    shader_pack &p = *pack;
    {
        const std::lock_guard held(p.lock);
        p.stopping = true;
        p.changed.notify_all();
    }
    for (std::thread &t : p.loaders) t.join();
    p.loaders.clear();
    for (std::thread &t : p.threads) t.join();
    p.threads.clear();
    drop_interp_cache();
    p.save(device, pipeline_cache, translator_stamp, !p.skipped);
    if (disc_found)
        std::fprintf(stderr, "[xenos] %llu programs read from the game's disc\n", static_cast<unsigned long long>(disc_found));
    if (p.warmed)
        std::fprintf(stderr, "[xenos] %llu programs found in the game's memory compiled before a draw had them, %.0f ms of work\n",
                     static_cast<unsigned long long>(p.warmed), static_cast<double>(p.warm_ns) / 1e6);
    if (p.report) {
        const auto ms = [](u64 ns) { return static_cast<double>(ns) / 1e6; };
        std::fprintf(stderr,
                     "[xenos] pipelines: %llu built at draws (%.1f ms, the longest %.1f ms); %llu built ahead by the pack's "
                     "threads, %llu waited for (%.1f ms), %llu of them not to leave their draw out (%.1f ms; %llu draws left out); "
                     "the threads built %llu (%llu failed) in %.1f ms of work, the last "
                     "%.1f s after the start (%llu of them a batch's lookahead, %llu batches looked through before their turn); the pack now %zu pipelines, %zu shaders\n",
                     static_cast<unsigned long long>(draw_builds), ms(draw_build_ns), ms(draw_build_max_ns),
                     static_cast<unsigned long long>(pack_hits), static_cast<unsigned long long>(pack_waits), ms(pack_wait_ns),
                     static_cast<unsigned long long>(draws_waited_for), ms(draws_waited_ns), static_cast<unsigned long long>(draws_left_out),
                     static_cast<unsigned long long>(p.thread_builds), static_cast<unsigned long long>(p.thread_failures),
                     ms(p.thread_ns), ms(nanoseconds(p.finished - p.began)) / 1000.0, static_cast<unsigned long long>(ahead_queued), static_cast<unsigned long long>(looked_further),
                     p.recipes.size(), p.shaders.size());
        std::fprintf(stderr, "[xenos] compile order: %llu jobs for draws with nothing to draw with, begun %.0f ms after they were asked for on average (the longest "
                             "%.0f ms); %llu for draws a slower pipeline drew for, %.0f ms (%.0f ms); %llu others; %llu of the others begun while one of the "
                             "first two kinds could have been\n", static_cast<unsigned long long>(p.taken[0]), p.taken[0] ? ms(p.stood_ns[0]) / static_cast<double>(p.taken[0]) : 0.0,
                     ms(p.stood_most[0]), static_cast<unsigned long long>(p.taken[1]), p.taken[1] ? ms(p.stood_ns[1]) / static_cast<double>(p.taken[1]) : 0.0, ms(p.stood_most[1]),
                     static_cast<unsigned long long>(p.taken[2]), static_cast<unsigned long long>(p.out_of_turn));
        if (settles)
            std::fprintf(stderr, "[xenos] %llu batches waited for general variants of two programs compiled before, %.1f ms each on average (the longest %.1f ms): "
                                 "%llu had so, %llu not by then\n", static_cast<unsigned long long>(settles), ms(settle_ns) / static_cast<double>(settles), ms(settle_most_ns),
                         static_cast<unsigned long long>(settled), static_cast<unsigned long long>(settle_left));
        if (p.asked_driver)
            std::fprintf(stderr, "[xenos] the driver was asked for %llu pipelines before their turn, had %llu of them (%.0f ms after a draw wanted one, on average); %.3f ms a question\n",
                         static_cast<unsigned long long>(p.asked_driver), static_cast<unsigned long long>(p.had), p.had ? ms(p.had_wait_ns) / static_cast<double>(p.had) : 0.0,
                         ms(p.ask_ns) / static_cast<double>(p.asked_driver));
        if (p.exports_built || !export_pipelines.empty())
            std::fprintf(stderr, "[xenos] memory exports: %zu pipelines used, %llu built ahead in %.1f ms of work; %llu of them found in the game's memory\n",
                         export_pipelines.size(), static_cast<unsigned long long>(p.exports_built), ms(p.export_ns), static_cast<unsigned long long>(early.exports_queued));
        if (fast_linking)
            std::fprintf(stderr, "[xenos] halves: %llu built (%llu failed) in %.1f ms of work; %llu pipelines linked of them (%.1f us each), %llu draws with a linked one "
                                 "(%llu of them without its early tests), %llu requests with a half missing\n",
                         static_cast<unsigned long long>(p.halves_built), static_cast<unsigned long long>(p.halves_failed), ms(p.half_ns),
                         static_cast<unsigned long long>(links_made), links_made ? static_cast<double>(link_ns) / 1e3 / static_cast<double>(links_made) : 0.0,
                         static_cast<unsigned long long>(link_draws), static_cast<unsigned long long>(link_plain_draws), static_cast<unsigned long long>(links_without));
    }
    for (auto &[key, made] : p.built) vkDestroyPipeline(device, made, nullptr);
    p.built.clear();
    for (auto &[key, made] : p.halves) vkDestroyPipeline(device, made, nullptr);
    p.halves.clear();
    for (auto &[key, m] : p.modules) vkDestroyShaderModule(device, m, nullptr);
    p.modules.clear();
    for (VkPipelineCache c : p.caches)
        if (c && c != pipeline_cache) vkDestroyPipelineCache(device, c, nullptr);
    p.caches.clear();
    if (pipeline_cache) vkDestroyPipelineCache(device, pipeline_cache, nullptr);
    pipeline_cache = VK_NULL_HANDLE;
    pack.reset();
}
