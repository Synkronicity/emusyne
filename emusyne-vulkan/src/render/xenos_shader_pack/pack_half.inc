VkPipeline xenos_renderer::pack_half(const recipe &r, part which, VkRenderPass pass, u32 unblended, bool ask, place where) {
    if (!pack) return VK_NULL_HANDLE;
    shader_pack &p = *pack;
    const u64 key = part_key(r, which);
    const std::lock_guard held(p.lock);
    if (p.queues.empty()) return VK_NULL_HANDLE;
    const auto found = p.halves.find(key);
    if (found != p.halves.end() && found->second) return found->second;
    if (!ask) return VK_NULL_HANDLE;
    auto &queue = p.queue_of(key, false);
    if (found == p.halves.end()) {
        if (const u64 of = which == VERTEX_HALF ? r.vs : r.ps; of && !p.shaders.count(of) && !(which == VERTEX_HALF && p.ahead_shaders.count(of)))
            return VK_NULL_HANDLE; // (0: the interpreter's; an open layout's has no draw's name)
        p.halves.try_emplace(key);
        p.pending.insert(key);
        p.put(queue, {r, key, pass, unblended, true, false, false, false, which}, where);
        p.half_asked();
        p.changed.notify_all();
    } else if (p.pending.count(key)) {
        // Queued as the pack opened, not begun: in front now.
        const auto it = std::find_if(queue.begin(), queue.end(), [&](const shader_pack::job &j) { return j.key == key; });
        if (it != queue.end() && !it->ahead) {
            shader_pack::job j = *it;
            j.ahead = true;
            if (j.spare) j.spare = false;
            if (j.found || j.form) p.opened_one(j), j.opening = false; // (a draw's now: not one the progress bar counts)
            p.found_left(j);
            j.found = j.form = false;
            queue.erase(it);
            p.put(queue, j, where);
            p.half_asked();
            p.changed.notify_all();
        }
    }
    return VK_NULL_HANDLE;
}

bool xenos_renderer::interp_queue(const recipe &state, bool ahead, place where) {
    if (!pack) return false;
    shader_pack &p = *pack;
    const u64 key = state.key();
    {
        const std::lock_guard held(p.lock);
        if (p.queues.empty() || p.building.count(key) || p.built.count(key)) return false;
        if (p.pending.count(key)) {
            if (ahead && p.queues.size() > p.lanes) p.forward(key, true, true, where);
            return false;
        }
    }
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(state.color[i]);
    const VkRenderPass pass = pass_for(color, state.msaa);
    if (!pass) return false;
    const u32 unblended = unblended_of(state);
    const std::lock_guard held(p.lock);
    if (!p.pending.insert(key).second) return false;
    shader_pack::job j{state, key, pass, unblended, ahead, true};
    if (p.queues.size() <= p.lanes) return false; // the interpreter off when the pack opened
    // The one that runs every program has the interpreter's lane to itself: a draw may wait for it, some ms where its kind was
    // built before. Those of the smaller sizes, which it draws for meanwhile, go with the draws' own pipelines: in that lane the
    // first of a kind, 100 to 200 ms of Metal's compiler, held up the large ones behind it by up to a second.
    // (Few states: all of them are built before the machine starts, open_pack.)
    const bool sized = !p.states_few && (state.interpolators || state.param_gen);
    if (ahead && !sized) j.weight = ~u64{0};
    else if (sized) j.spare = !ahead, where = place::BEHIND;
    auto &queue = p.queue_of(key, !sized);
    if (ahead) p.put(queue, j, where);
    else queue.push_back(j);
    p.changed.notify_all();
    return true;
}
