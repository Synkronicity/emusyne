// XBOX360_RESOLVE_CENSUS=from,to[,every]: each resolve in those frames (every `every`th of them),
// as the resolve trace prints it, its path left alone (a traced resolve is converted on the CPU),
// and each texture their draws read and how (xenos_draw.cpp texture_census_now).
bool census_on(u64 f) {
    static const std::array<u64, 3> census_frames = [] {
        const char *e = test_env("XBOX360_RESOLVE_CENSUS");
        if (!e) return std::array<u64, 3>{~0ull, 0, 1};
        char *end{};
        const u64 from = std::strtoull(e, &end, 0);
        const u64 to = *end == ',' ? std::strtoull(end + 1, &end, 0) : from;
        const u64 every = *end == ',' ? std::max<u64>(1, std::strtoull(end + 1, nullptr, 0)) : 1;
        return std::array<u64, 3>{from, to, every};
    }();
    return f >= census_frames[0] && f <= census_frames[1] && f % census_frames[2] == 0;
}
