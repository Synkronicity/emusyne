VkPipeline xenos_renderer::pack_general(const recipe &general, const X::shader &vs, const X::shader &ps, bool soon, u64 cost, bool spare) {
    if (!pack || general.wire) return VK_NULL_HANDLE;
    shader_pack &p = *pack;
    const u64 key = general.key();
    {
        const std::lock_guard held(p.lock);
        if (const auto found = p.built.find(key); found != p.built.end()) {
            const VkPipeline made = found->second;
            p.built.erase(found);
            ++pack_hits;
            {
                const std::lock_guard guard(early.lock);
                early.taken += early.keys.erase(key);
            }
            return made;
        }
        // (Not put in front where it waits: this draw's own is, and is the sooner built. But for one among the spare jobs that a
        // draw now has nothing else for.)
        if (!p.queues.empty() && p.weighed && cost && !spare && p.pending.count(key)) p.missed(key, p.weight_of(general, cost), batch_number);
        if (p.queues.empty() || p.pending.count(key) || p.building.count(key) || p.known.count(key)) return VK_NULL_HANDLE;
    }
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(general.color[i]);
    const VkRenderPass pass = pass_for(color, general.msaa);
    if (!pass) return VK_NULL_HANDLE;
    // Its shaders' words with it. One with its vertex program's open layout (general_at) is not the pack's: no shader of the
    // pack's file has the form's hash. Its key is kept as asked for once.
    if (general.vs == vs.hash) pack_note(general, vs, ps);
    const u32 unblended = unblended_of(general);
    const std::lock_guard held(p.lock);
    if (general.vs != vs.hash) {
        if (!p.known.insert(key).second) return VK_NULL_HANDLE;
        for (const X::shader *s : {&vs, &ps})
            if (p.shaders.emplace(s->hash, shader_pack::packed_shader{s->pixel, s->words}).second) p.shader_order.push_back(s->hash);
    }
    if (!p.pending.insert(key).second) return VK_NULL_HANDLE;
    // (Its two programs compiled before, each beside any other: some ms for a thread, so in front of what is still to compile,
    // and waited for by its batch: pack_settle.)
    static const bool settles_on = !(test_env("XBOX360_SETTLE") && test_env("XBOX360_SETTLE")[0] == '0');
    const bool no_pixels = p.weighed && !draws_pixels(general, unblended);
    const bool quick = settles_on && !spare && inputs_kept &&
                       p.compiled.contains(general.vs ? module_key(general.vs, general.prim == 8, no_pixels ? 2 : 1, general.depth_export & GUARDS_KNOWN, {}, general.vs_guards)
                                                      : shader_pack::mixed_vertex(general.prim == 8)) &&
                       (no_pixels || ((general.depth_export & INPUTS_KEPT) && p.compiled_for.contains(shader_pack::code_of(general))));
    if (quick) p.quick.insert(key), p.quick_seen = true, quick_asked = true;
    if (spare) p.queue_of(key, false).push_back({general, key, pass, unblended, false, false, false, true});
    else if (p.weighed && (cost || quick)) {
        shader_pack::job j{general, key, pass, unblended, true};
        j.weight = quick ? shader_pack::QUICK : p.weight_of(general, cost), j.drawn = batch_number;
        j.stageless = no_pixels;
        p.put(p.queue_of(key, false), j, place::FRONT);
    } else if (soon) p.queue_of(key, false).push_front({general, key, pass, unblended, true});
    else p.queue_of(key, false).push_back({general, key, pass, unblended});
    ++general_asked;
    p.changed.notify_all();
    return VK_NULL_HANDLE;
}
