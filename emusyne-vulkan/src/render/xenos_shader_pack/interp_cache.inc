void xenos_renderer::open_interp_cache() {
    // By the interpreter's own shaders: another build's with the same ones reads it, one with others starts anew.
    const u64 stamp = interp_stamp;
    const VkPhysicalDeviceProperties &props = vk->props;
    const char *given = test_env("XBOX360_INTERP_CACHE");
    const std::string base = given && *given ? std::string(given) : cache_folder();
    std::vector<u8> cached;
    if (!base.empty()) {
        char name[96];
        std::snprintf(name, sizeof name, "xenos-interpreter-%016llx-%04x-%04x-%02x%02x%02x%02x.bin", static_cast<unsigned long long>(stamp), props.vendorID,
                      props.deviceID, props.pipelineCacheUUID[0], props.pipelineCacheUUID[1], props.pipelineCacheUUID[2], props.pipelineCacheUUID[3]);
        interp_cache_path = (std::filesystem::path(base) / name).string();
        read_file(interp_cache_path, cached);
    }
    VkPipelineCacheCreateInfo create{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    create.initialDataSize = cached.size();
    create.pInitialData = cached.empty() ? nullptr : cached.data();
    if (vkCreatePipelineCache(device, &create, nullptr, &interp_cache) != VK_SUCCESS) {
        create.initialDataSize = 0, create.pInitialData = nullptr;
        if (vkCreatePipelineCache(device, &create, nullptr, &interp_cache) != VK_SUCCESS) interp_cache = VK_NULL_HANDLE;
        cached.clear();
    }
    interp_cache_bytes = cached.size();
}

void xenos_renderer::save_interp_cache() const {
    std::vector<u8> data;
    if (!interp_cache || interp_cache_path.empty() || !cache_data(device, interp_cache, data) || data.size() <= interp_cache_bytes) return;
    write_file(interp_cache_path, data);
    interp_cache_bytes = data.size();
    // A build whose interpreter's shaders are others leaves its file (~25 MB): the two newest of this device's kept.
    const std::filesystem::path own = interp_cache_path;
    const std::string name = own.filename().string(), before = "xenos-interpreter-", after = name.substr(std::min(name.size(), before.size() + 16));
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    std::error_code none;
    for (const auto &f : std::filesystem::directory_iterator(own.parent_path(), none))
        if (const std::string n = f.path().filename().string(); n.size() == name.size() && n != name && n.starts_with(before) && n.ends_with(after))
            files.emplace_back(f.last_write_time(none), f.path());
    std::sort(files.rbegin(), files.rend());
    for (size_t i = 1; i < files.size(); ++i) std::filesystem::remove(files[i].second, none), std::filesystem::remove(files[i].second.string() + ".kinds", none);
}

void xenos_renderer::wait_interp() {
    if (!pack || !interp_cache) return;
    shader_pack &p = *pack;
    const auto start = clock_type::now();
    u32 states = 0;
    {
        std::unique_lock held(p.lock);
        p.hurry = true;
        states = p.interp_waiting;
        p.changed.notify_all();
        p.changed.wait(held, [&] { return !p.interp_waiting || p.stopping; });
        p.hurry = false;
    }
    if (interp_kinds && !interp_kinds_built && !p.stopping) {
        const auto *bytes = reinterpret_cast<const u8 *>(&interp_kinds);
        write_file(interp_cache_path + ".kinds", {bytes, bytes + sizeof interp_kinds});
        interp_kinds_built = true;
    }
    const double seconds = std::chrono::duration<double>(clock_type::now() - start).count();
    if (seconds > 1) std::fprintf(stderr, "[xenos] the shader interpreter's %u commonest pipelines built in %.1f s, before the machine starts (kept for every game: %s)\n", states,
                                  seconds, interp_cache_path.empty() ? "nowhere" : interp_cache_path.c_str());
    // XBOX360_PACK_WAIT=1 (a benchmark): the pack's pipelines all built before the machine starts, how long said.
    if (test_env("XBOX360_PACK_WAIT")) {
        std::unique_lock held(p.lock);
        // (=whole: as the app waits, for the whole ones and the general variants' halves.)
        if (fast_linking == 1 && test_env("XBOX360_PACK_WAIT")[0] == 'w') {
            p.arrange(true);
            p.hurry = true;
            p.changed.notify_all();
            p.changed.wait(held, [&] { return (!p.exports_opening && !p.general_opening && !p.whole_opening) || p.stopping; });
            p.hurry = false, p.waited = p.unsaved;
            p.changed.notify_all();
            p.drop_halves();
            std::fprintf(stderr, "[xenos] the pack's whole pipelines and the general variants' halves built %.2f s after it opened: %llu whole, %llu halves, %.1f and %.1f s of work "
                                 "on %zu threads; %zu jobs left behind them\n",
                         std::chrono::duration<double>(clock_type::now() - p.began).count(), static_cast<unsigned long long>(p.thread_builds),
                         static_cast<unsigned long long>(p.halves_built), p.thread_ns / 1e9, p.half_ns / 1e9, p.threads.size(), p.pending.size());
            return;
        }
        p.changed.wait(held, [&] { return (p.pending.empty() && p.building.empty()) || p.stopping; });
        p.waited = p.unsaved;
        p.changed.notify_all();
        std::fprintf(stderr, "[xenos] the pack's pipelines all built %.2f s after it opened: %llu, %.1f s of work on %zu threads\n",
                     std::chrono::duration<double>(p.finished - p.began).count(), static_cast<unsigned long long>(p.thread_builds), p.thread_ns / 1e9, p.threads.size());
    }
}
