void core::print_census() const {
    std::vector<std::pair<u64, const PPC::op_entry *>> rows;
    u64 total = 0;
    for (const auto &[e, n] : census) {
        rows.push_back({n, e});
        total += n;
    }
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    std::fprintf(stderr, "[xbox360 census] %llu instructions, %zu kinds\n", static_cast<unsigned long long>(total),
                 rows.size());
    u64 running = 0;
    for (const auto &[n, e] : rows) {
        running += n;
        std::fprintf(stderr, "[xbox360 census] %-10s %12llu %6.2f%% %6.2f%%\n", e->name, static_cast<unsigned long long>(n),
                     100.0 * static_cast<double>(n) / static_cast<double>(total),
                     100.0 * static_cast<double>(running) / static_cast<double>(total));
    }
}
