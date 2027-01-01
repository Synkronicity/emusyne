void xenos_renderer::general_halves(const recipe &general, const X::shader &vs, const X::shader &ps) {
    if (!pack || general.wire) return;
    shader_pack &p = *pack;
    const u64 key = general.key();
    {
        const std::lock_guard held(p.lock);
        if (p.queues.empty() || p.known.count(key)) return;
    }
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(general.color[i]);
    const VkRenderPass pass = pass_for(color, general.msaa);
    if (!pass) return;
    pack_note(general, vs, ps); // (its shaders' words with it)
    const u32 unblended = unblended_of(general);
    const std::lock_guard held(p.lock);
    for (const part which : {PIXEL_HALF, VERTEX_HALF})
        if (const u64 half = part_key(general, which); p.halves.try_emplace(half).second) {
            p.pending.insert(half);
            p.queue_of(half, false).push_back({general, half, pass, unblended, false, false, false, false, which});
        }
    ++general_asked;
    p.changed.notify_all();
}

void xenos_renderer::stand_in_met(const recipe &r, u64 key, const recipe &general) {
    if (!pack || r.wire) return;
    const auto [at, fresh] = stand_ins.try_emplace(stand_in_key(general), key);
    if (fresh || !at->second || at->second == key) return;
    at->second = 0;
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(general.color[i]);
    const VkRenderPass pass = pass_for(color, general.msaa);
    if (!pass) return;
    const u32 unblended = unblended_of(general);
    shader_pack &p = *pack;
    const std::lock_guard held(p.lock);
    if (p.queues.empty()) return;
    // (Its shaders' words are the pack's by now: pack_note. Behind what draws wait for, and on the spare jobs' threads.)
    for (const part which : {PIXEL_HALF, VERTEX_HALF})
        if (const u64 half = part_key(general, which); p.halves.try_emplace(half).second) {
            p.pending.insert(half);
            p.queue_of(half, false).push_back({general, half, pass, unblended, false, false, false, true, which, true});
        }
    ++stand_in_asked;
    p.changed.notify_all();
}

VkPipeline xenos_renderer::general_waited(const X::render_command &c, u32 interpolators, u32 param_gen, bool rounds) {
    if (!pack || general_mode() != 1 || !has_general(*c.ps)) return VK_NULL_HANDLE;
    shader_pack &p = *pack;
    note_form(*c.vs); // (general_at's)
    const recipe own = recipe_of(c, interpolators, param_gen, nullptr, rounds), any = general_at(own);
    const u64 own_key = own.key(), any_key = any.key();
    if (own.wire || own_key == any_key || !general_for(own, c)) return VK_NULL_HANDLE;
    bool made = false;
    {
        const std::lock_guard held(p.lock);
#if defined(__APPLE__)
        made = p.modules.count(module_key(any.ps, any.interpolators, any.param_gen, any.depth_export, any.fetches, any.ps_guards)) != 0;
#endif
        if (!made && !p.building.count(any_key) && !p.built.count(any_key)) return VK_NULL_HANDLE;
    }
    const auto from = std::chrono::steady_clock::now();
    VkPipeline got = pack_general(any, *c.vs, *c.ps, true);
    u64 key = any_key;
    if (!got) {
        bool waiting = false;
        if (made) got = pack_take(any_key, true, waiting, false, 0); // (to the front, where it waits in a queue)
        std::unique_lock held(p.lock);
        if (!got) {
            const auto there = [&] {
                return p.built.count(own_key) || p.built.count(any_key) || (!p.pending.count(any_key) && !p.building.count(any_key));
            };
            while (!pack_wait(held, 1000, there)) {}
            for (const u64 k : {own_key, any_key})
                if (const auto found = p.built.find(k); found != p.built.end()) {
                    got = found->second, key = k;
                    p.built.erase(found);
                    ++pack_hits;
                    break;
                }
        }
    }
    const u64 ns = nanoseconds(clock_type::now() - from);
    ++job_now.waited, job_now.waited_ns += ns;
    if (!got) return VK_NULL_HANDLE;
    ++general_waits, general_waits_ns += ns;
    if (key == own_key) pack_note(own, *c.vs, *c.ps);
    else ++general_draws;
    return pipelines[key] = got;
}
