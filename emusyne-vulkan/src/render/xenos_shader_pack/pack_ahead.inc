void xenos_renderer::look_further() {
    static const char *const given = test_env("XBOX360_LOOK_FURTHER");
    if (!pack || (given ? *given == '0' : interp_dynamic)) return;
    for (;;) {
        std::shared_ptr<const X::command_list> batch;
        {
            const std::lock_guard held(coming.lock);
            for (auto &b : coming.batches)
                if (!b.looked) {
                    b.looked = true;
                    batch = b.commands;
                    break;
                }
        }
        if (!batch) return;
        ++looked_further;
        for (size_t n = 0; n < batch->size(); ++n)
            if (const X::render_command &c = (*batch)[n]; c.what == X::render_command::kind::draw) pack_ahead(c, nullptr, false, place::BEHIND);
    }
}

VkPipeline xenos_renderer::pack_ahead(const X::render_command &c, const formats *in_pass, bool rounds, place where) {
    if (!pack || !c.vs || !c.ps) return VK_NULL_HANDLE;
    shader_pack &p = *pack;
    u32 interpolators, param_gen;
    draw_inputs(c, interpolators, param_gen);
    const recipe r = recipe_of(c, interpolators, param_gen, in_pass, rounds);
    const u64 key = r.key();
    if (r.wire) return VK_NULL_HANDLE;
    if (const auto found = pipelines.find(key); found != pipelines.end()) return found->second;
    note_form(*c.vs); // (open_of's below)
    // Its state's interpreter pipeline in front of it (queued after it, both to the front): what draws
    // it while its own is built, a few ms where Metal has compiled the state before.
    const auto interp_ahead = [&] {
        if (!interp_mode) return;
        if (!interp_pipelines.count(interp_recipe(r).key())) interp_queue(interp_recipe(r), true, where);
        if (const recipe fitting = interp_recipe(r, interp_sizes(c)); !interp_pipelines.count(fitting.key())) interp_queue(fitting, true, where);
    };
    // Its two halves, or with open_states its program's open ones, asked for: true where both are built.
    const auto halves_ahead = [&] {
        const recipe half = open_states ? open_of(r) : r;
        formats color{};
        for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(half.color[i]);
        const VkRenderPass pass = pass_for(color, half.msaa);
        if (!pass) return false;
        const u32 unblended = unblended_of(half);
        const VkPipeline vertex = pack_half(half, VERTEX_HALF, pass, unblended, true, where), pixel = pack_half(half, PIXEL_HALF, pass, unblended, true, where);
        return vertex && pixel;
    };
    bool theirs = false, built = false;
    {
        const std::lock_guard held(p.lock);
        if (p.queues.empty()) return VK_NULL_HANDLE;
        theirs = p.known.count(key) || p.pending.count(key) || p.building.count(key);
        built = p.built.count(key) != 0;
    }
    if (theirs || built) {
        // Its own queued or being built (not begun: the draw goes without it), so its state's too.
        if (!built && fast_linking && !linked.count(key))
            if (halves_ahead()) return VK_NULL_HANDLE; // linked at its draw
        if (!built && !(fast_linking && linked.count(key))) interp_ahead();
        return VK_NULL_HANDLE;
    }
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) return VK_NULL_HANDLE;
    const u32 unblended = unblended_of(r);
    const u64 cost = p.weighed ? interp_estimate(c, !pixels_idle(r, c)) : 0;
    const bool no_pixels = p.weighed && !draws_pixels(r, unblended);
    // Where every pair of programs has a general variant (general_first): that one in front (general_always: one compile draws
    // for every state the pair is drawn in), and this draw's own for the draws it then stands in for (rank::SLOWER; the ridge of
    // Rise of the Tomb Raider, all draws by general variants: 351 ms of the GPU for four pictures, 211 by their own). Without
    // general_always only where the general one is at hand, a pipeline already or its pixel program compiled before (a found
    // program's, warm_ahead: some ms then); else the draw's own in front, the interpreter drawing for it, and the general one
    // among the spare jobs.
    bool behind = false;
    if (p.weighed && general_first && general_for(r, c)) note_form(*c.vs); // (general_at's)
    // (One with no pixel stage has no general variant: its own with its vertex program's form in front, stageless_at.)
    const bool stageless = p.weighed && general_first && !general_for(r, c) && stageless_for(r, c);
    if (p.weighed && general_first && (stageless || general_for(r, c)) && (stageless ? stageless_at(r) : general_at(r)).key() != key) {
        const recipe any = stageless ? stageless_at(r) : general_at(r);
        const u64 any_key = any.key();
        behind = pipelines.count(any_key) != 0;
        if (!behind) {
            {
                const std::lock_guard held(p.lock);
                behind = general_always || p.built.count(any_key) ||
                         p.compiled.contains(module_key(any.ps, any.interpolators, any.param_gen, any.depth_export, any.fetches, any.ps_guards));
            }
            if (const VkPipeline made = pack_general(any, *c.vs, *c.ps, false, behind ? cost : 0, !behind)) pipelines[any_key] = made;
            // Its vertex program still to compile: its pixel program beside the interpreter's vertex stage meanwhile (general_mixed),
            // asked for here so that the batch waits for it (pack_settle).
            if (general_mixed && general_open && !stageless && !pipelines.count(any_key) && !pack_vertex_compiled(any))
                if (const recipe mixed = mixed_of(any); !pipelines.count(mixed.key()))
                    if (const VkPipeline made = pack_general(mixed, *c.vs, *c.ps, false, cost)) pipelines[mixed.key()] = made;
        }
    }
    {
        const std::lock_guard held(p.lock);
        // Its shaders' words for the threads' modules (kept in the pack's file with them).
        for (const X::shader *s : {&*c.vs, &*c.ps})
            if (p.shaders.emplace(s->hash, shader_pack::packed_shader{s->pixel, s->words}).second) p.shader_order.push_back(s->hash);
        if (!fast_linking) {
            p.pending.insert(key);
            if (behind) {
                if (p.owed < p.queues.size()) p.marks.try_emplace(key);
                shader_pack::job own{r, key, pass, unblended, false, false, false, true};
                own.stageless = no_pixels;
                p.used_one(std::move(own));
            } else {
                shader_pack::job j{r, key, pass, unblended, true};
                j.stageless = no_pixels;
                if (p.weighed) j.weight = p.weight_of(r, cost), j.drawn = batch_number;
                p.put(p.queue_of(key, false), j, where);
            }
        } else if (fast_linking == 1 && open_states != 2) {
            p.pending.insert(key);
            if (p.owed < p.queues.size()) p.marks.try_emplace(key), p.owed_one({r, key, pass, unblended, false, false, false, true});
            else p.queue_of(key, false).push_back({r, key, pass, unblended, false, false, false, true});
        }
        ++ahead_queued;
        p.changed.notify_all();
    }
    if (fast_linking && halves_ahead()) return VK_NULL_HANDLE; // linked at its draw
    interp_ahead();
    return VK_NULL_HANDLE;
}
