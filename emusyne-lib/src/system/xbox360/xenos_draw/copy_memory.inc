bool copy_memory(const u8 *ram, u64 ram_size, u32 address, u32 bytes, render_command &out, i32 &index, const char *what,
                 char *why, size_t why_size) {
    if (u64{address} + bytes > ram_size) {
        std::snprintf(why, why_size, "Xenos draw: %s at %08x (%u bytes) is outside RAM", what, address, bytes);
        return false;
    }
    for (size_t i = 0; i < out.memory.size(); ++i)
        if (out.memory[i].address == address && out.memory[i].bytes.size() == bytes) {
            index = static_cast<i32>(i);
            return true;
        }
    index = static_cast<i32>(out.memory.size());
    note_read(address, bytes);
    // XBOX360_COPY_CENSUS=1: the bytes captured, by what, printed each 1 GB.
    static const bool census = test_env("XBOX360_COPY_CENSUS") != nullptr;
    if (census) {
        static std::map<std::string, std::pair<u64, u64>> by_what;
        // The distinct places copied (address and length) and their bytes: what a cache of them would
        // copy once in the window.
        static std::map<std::string, std::map<std::pair<u32, u32>, u32>> places;
        static u64 total = 0;
        auto &[n, b] = by_what[what];
        ++n;
        b += bytes;
        ++places[what][{address, bytes}];
        if ((total += bytes) >= (u64{1} << 30)) {
            std::fprintf(stderr, "[xenos copy] the last GB:");
            for (const auto &[w, v] : by_what) {
                u64 distinct_bytes = 0;
                for (const auto &[at, times] : places[w]) distinct_bytes += at.second;
                std::fprintf(stderr, " %s %llu (%.0f MB; %zu places, %.0f MB);", w.c_str(), static_cast<unsigned long long>(v.first),
                             v.second / 1048576.0, places[w].size(), distinct_bytes / 1048576.0);
            }
            std::fprintf(stderr, "\n");
            // The places that copied the most bytes, of each kind.
            for (const auto &[w, m] : places) {
                std::vector<std::pair<u64, std::pair<u32, u32>>> top;
                for (const auto &[at, times] : m) top.push_back({u64{times} * at.second, at});
                std::sort(top.rbegin(), top.rend());
                std::fprintf(stderr, "[xenos copy]   %s, the most:", w.c_str());
                for (size_t i = 0; i < top.size() && i < 6; ++i)
                    std::fprintf(stderr, " %08x+%x x%llu (%.0f MB);", top[i].second.first, top[i].second.second,
                                 static_cast<unsigned long long>(top[i].first / top[i].second.second), top[i].first / 1048576.0);
                std::fprintf(stderr, "\n");
            }
            by_what.clear();
            places.clear();
            total = 0;
        }
    }
    out.memory.push_back({address, std::vector<u8>(ram + address, ram + address + bytes)});
    return true;
}
