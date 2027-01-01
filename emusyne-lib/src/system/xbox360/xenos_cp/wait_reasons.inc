namespace {
struct wait_reason {
    u64 count{}, ticks{};
};
std::mutex wait_reasons_lock;
std::map<std::string, wait_reason> wait_reasons;
// The reason with its hex numbers (4 digits or more) blanked: one line per kind of wait.
std::string reason_kind(const char *reason) {
    std::string out;
    for (const char *p = reason; *p;) {
        size_t n = 0;
        while (std::isxdigit(static_cast<unsigned char>(p[n]))) ++n;
        if (n >= 4 && (p == reason || !std::isalnum(static_cast<unsigned char>(p[-1])))) {
            out += '#';
            p += n;
        } else if (n) {
            out.append(p, n);
            p += n;
        } else out += *p++;
    }
    return out;
}
} // namespace

void core::clear_wait_reasons() {
    const std::lock_guard held(wait_reasons_lock);
    wait_reasons.clear();
}

void core::print_wait_reasons(double seconds) {
    const std::lock_guard held(wait_reasons_lock);
    if (wait_reasons.empty()) return;
    std::vector<std::pair<std::string, wait_reason>> v(wait_reasons.begin(), wait_reasons.end());
    std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second.ticks > b.second.ticks; });
    u64 hz;
    hz = emu_rdtsc_hz();
    for (size_t i = 0; i < v.size() && i < 25; ++i)
        std::fprintf(stderr, "[xbox360 profile]   wait: %.1f a second, %.0f us each: %s\n", v[i].second.count / seconds,
                     1e6 * v[i].second.ticks / hz / v[i].second.count, v[i].first.c_str());
    wait_reasons.clear();
}
