// Whether a query's result still to be written lies over the block at `at`.
bool core::zpd_waits_over(u32 at) const {
    const auto over = [&](const zpd_wait &w) { return w.at < at + 32 && at < w.at + 32; };
    for (u32 line = at / 32; line <= (at + 28) / 32; ++line)
        if (const auto *l = zpd_lines.find(line)) {
            if (over({l->last})) return true;
            // (Blocks at places that are no multiple of 32, beside each other in the line.)
            if (std::any_of(zpd_waiting.begin(), zpd_waiting.end(), over)) return true;
        }
    return false;
}

void core::zpd_waits(u32 at) {
    zpd_waiting.push_back({at, 0});
    for (u32 line = at / 32; line <= (at + 28) / 32; ++line) zpd_lines.add(line, at);
}

void core::zpd_waits_no_more() {
    const u32 at = zpd_waiting.front().at;
    zpd_waiting.pop_front();
    for (u32 line = at / 32; line <= (at + 28) / 32; ++line) zpd_lines.take(line);
}
