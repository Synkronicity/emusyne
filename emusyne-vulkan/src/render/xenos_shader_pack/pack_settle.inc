bool xenos_renderer::pack_vertex_compiled(const recipe &general) const {
    if (!pack) return true;
    const std::lock_guard held(pack->lock);
    return pack->compiled.contains(module_key(general.vs, general.prim == 8, 1, general.depth_export & GUARDS_KNOWN, {}, general.vs_guards));
}

void xenos_renderer::pack_settle() {
    quick_asked = false;
    if (!pack) return;
    shader_pack &p = *pack;
    std::unique_lock held(p.lock);
    const auto left = [&] {
        std::erase_if(p.quick, [&](u64 key) { return !p.pending.count(key) && !p.building.count(key); });
        return p.quick.size();
    };
    const size_t asked = left();
    if (!asked) return;
    // While they come: until none is left, none came for SETTLE_STALL_US (one the driver compiles after all), or SETTLE_MOST_US.
    const auto from = clock_type::now(), end = from + std::chrono::microseconds(SETTLE_MOST_US);
    auto came = from;
    for (size_t last = asked;;) {
        const size_t now_left = left();
        const auto now = clock_type::now();
        if (now_left != last) last = now_left, came = now;
        if (!now_left || now >= end || now - came >= std::chrono::microseconds(SETTLE_STALL_US)) break;
        p.changed.wait_until(held, std::min(end, came + std::chrono::microseconds(SETTLE_STALL_US)));
    }
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock_type::now() - from).count());
    ++settles, settled += asked - p.quick.size(), settle_left += p.quick.size(), settle_ns += ns, settle_most_ns = std::max(settle_most_ns, ns);
    job_now.settle_ns += ns, job_now.settled += static_cast<u32>(asked);
    // (XBOX360_PIPELINE_TIMES=1)
    static const bool each = test_env("XBOX360_PIPELINE_TIMES") != nullptr;
    if (each) {
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos settle] %s %zu general variants of compiled programs waited for %.1f ms, %zu not had\n", stamp, asked, static_cast<double>(ns) / 1e6, p.quick.size());
    }
    p.quick.clear();
}

VkPipeline xenos_renderer::pack_built(u64 key) {
    if (!pack) return VK_NULL_HANDLE;
    const std::lock_guard held(pack->lock);
    const auto found = pack->built.find(key);
    if (found == pack->built.end()) return VK_NULL_HANDLE;
    const VkPipeline made = found->second;
    pack->built.erase(found);
    ++pack_hits;
    return made;
}

// A draw with an open variant: its whole pipeline is needed (shader_pack::owed).
void xenos_renderer::open_drawn(linked_one &l, u64 key, const X::render_command &c) {
    if (!l.cost) {
        l.cost = interp_estimate(c) + 1;
        const std::lock_guard held(pack->lock);
        pack->owe(key);
        if (const auto m = pack->marks.find(key); m != pack->marks.end()) l.mark = &m->second;
    }
    if (l.mark) l.mark->drawn(batch_number, l.cost), pack->batch_now.store(batch_number, std::memory_order_relaxed);
}

void xenos_renderer::pack_weigh() {
    if (batch_interpreted.empty()) return;
    // XBOX360_PIPELINE_TIMES=1: what the interpreter likely spent on this batch, and on which few.
    static const bool each = test_env("XBOX360_PIPELINE_TIMES") != nullptr;
    if (each) {
        u64 all = 0;
        std::vector<std::pair<u64, u64>> most;
        for (const auto &[key, cost] : batch_interpreted) all += cost, most.push_back({cost, key});
        std::ranges::sort(most, std::greater{});
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos interpreted] %s batch %llu: %zu pipelines' draws, %.1f M units, the most %.1f M, first 4 %.1f M\n", stamp, static_cast<unsigned long long>(batch_number),
                     most.size(), all / 1e6, most[0].first / 1e6, std::accumulate(most.begin(), most.begin() + std::min<size_t>(4, most.size()), 0.0, [](double a, const auto &m) { return a + m.first / 1e6; }));
    }
    if (pack && pack->weighed) {
        const std::lock_guard held(pack->lock);
        pack->weigh(batch_interpreted, batch_number);
    }
    batch_interpreted.clear();
}

u64 xenos_renderer::pack_builds() const { return pack ? pack->builds.load(std::memory_order_acquire) : 0; }
