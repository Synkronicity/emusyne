std::shared_ptr<shader> load_shader(bool pixel, std::vector<u32> words) {
    const u64 h = shader_hash(pixel, words);
    static std::mutex lock;
    static std::unordered_multimap<u64, std::shared_ptr<shader>> parsed;
    {
        const std::lock_guard held(lock);
        const auto [from, to] = parsed.equal_range(h);
        for (auto it = from; it != to; ++it)
            if (it->second->pixel == pixel && it->second->words == words) return it->second;
    }
    auto s = parse_shader(pixel, std::move(words));
    const std::lock_guard held(lock);
    if (parsed.size() >= 8192) parsed.clear();
    parsed.emplace(h, s);
    return s;
}
