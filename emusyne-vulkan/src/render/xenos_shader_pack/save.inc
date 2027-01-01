std::vector<u8> xenos_renderer::shader_pack::contents() {
    std::vector<u8> data(sizeof(pack_header));
    pack_header header;
    header.shaders = static_cast<u32>(shader_order.size());
    header.recipes = static_cast<u32>(recipes.size());
    const auto put = [&](const void *bytes, size_t n) {
        const auto *b = static_cast<const u8 *>(bytes);
        data.insert(data.end(), b, b + n);
    };
    for (const u64 hash : shader_order) {
        const packed_shader &s = shaders.at(hash);
        const u32 head[2] = {s.pixel ? 1u : 0u, static_cast<u32>(s.words.size())};
        put(head, sizeof head);
        put(s.words.data(), s.words.size() * 4);
    }
    put(recipes.data(), recipes.size() * sizeof(recipe));
    header.check = fnv(0xcbf29ce484222325ull, data.data() + sizeof header, data.size() - sizeof header);
    std::memcpy(data.data(), &header, sizeof header);
    return data;
}

void xenos_renderer::shader_pack::save(VkDevice device, VkPipelineCache worker_cache, u64 stamp, bool caches_too) {
    std::vector<u8> data;
    disc_mark mark;
    bool marks = false;
    {
        const std::lock_guard held(lock);
        if (dirty && !path.empty()) data = contents();
        dirty = false;
        if (caches_too) unsaved = waited = false;
        mark.stamp = stamp, mark.programs = std::max(disc_programs_before, warmed + found_built);
        mark.bytes = disc_marked ? disc_marked : warming || found_opening ? 0 : disc_read_bytes;
        marks = caches_too && (mark.bytes != disc_written_bytes || mark.programs != disc_written_programs);
    }
    if (!data.empty()) write_file(path, data);
    if (!caches_too || cache_path.empty()) return;
    const auto from = clock_type::now();
    cache_header header;
    header.stamp = stamp;
    std::vector<VkPipelineCache> all{worker_cache};
    for (const VkPipelineCache c : caches)
        if (c != worker_cache && all.size() < MAX_CACHES) all.push_back(c);
    header.caches = static_cast<u32>(all.size());
    std::vector<u8> out(sizeof header);
    for (size_t i = 0; i < all.size(); ++i) {
        const size_t before = out.size();
        if (!cache_append(device, all[i], out)) return;
        header.bytes[i] = out.size() - before;
    }
    std::memcpy(out.data(), &header, sizeof header);
    if (out.size() != caches_bytes) { // (a cache only grows)
        write_file(cache_path, out);
        caches_bytes = out.size();
        if (report)
            std::fprintf(stderr, "[xenos] the driver's caches written: %.1f MB in %.0f ms\n", static_cast<double>(out.size()) / 1e6,
                         std::chrono::duration<double, std::milli>(clock_type::now() - from).count());
    }
    // (After the caches: a mark without them would leave the disc unread and its programs to the game's draws.)
    if (!marks) return;
    std::vector<u8> marked(sizeof mark);
    std::memcpy(marked.data(), &mark, sizeof mark);
    write_file(cache_path + ".disc", marked);
    const std::lock_guard held(lock);
    disc_written_bytes = mark.bytes, disc_written_programs = mark.programs;
}
