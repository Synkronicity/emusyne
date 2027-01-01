VkPipeline xenos_renderer::pipeline_there(const X::render_command &c) const {
    if (!c.vs || !c.ps) return VK_NULL_HANDLE;
    u32 interpolators, param_gen;
    draw_inputs(c, interpolators, param_gen);
    const recipe r = recipe_of(c, interpolators, param_gen, nullptr);
    if (r.wire) return VK_NULL_HANDLE;
    const auto found = pipelines.find(r.key());
    return found != pipelines.end() ? found->second : VK_NULL_HANDLE;
}

VkPipeline xenos_renderer::pipeline_waited(const X::render_command &c, u32 interpolators, u32 param_gen, const formats *in_pass, u32 &wait_ms, bool rounds) {
    const recipe r = recipe_of(c, interpolators, param_gen, in_pass, rounds);
    const u64 key = r.key();
    const auto from = std::chrono::steady_clock::now();
    bool not_ready = false;
    const VkPipeline p = pack_take(key, true, not_ready, false, wait_ms, true);
    const u64 ns = ns_since(from);
    wait_ms -= std::min(wait_ms, static_cast<u32>(ns / 1'000'000));
    ++job_now.waited, job_now.waited_ns += ns;
    if (stall_lines < 2000) {
        ++stall_lines;
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos] %s a draw waited %.1f ms for its pipeline %016llx, not to be left out%s\n", stamp, ns / 1e6,
                     static_cast<unsigned long long>(key), p ? "" : ": not built in the time its batch has for that");
    }
    if (!p) return VK_NULL_HANDLE;
    ++draws_waited_for;
    draws_waited_ns += ns;
    pack_note(r, *c.vs, *c.ps);
    return pipelines[key] = p;
}

VkPipeline xenos_renderer::pipeline(const X::render_command &c, u32 interpolators, u32 param_gen, std::string &error,
                                    const formats *in_pass, bool rounds) {
    const recipe r = recipe_of(c, interpolators, param_gen, in_pass, rounds);
    const u64 key = r.key();
    pipeline_not_ready = false;
    open_given = mixed_given = whole_given = false;
    if (const auto found = pipelines.find(key); found != pipelines.end()) return found->second;
    // Built ahead by the shader pack's threads (from an earlier run's pack, or this batch's lookahead,
    // whose recipe the pack keeps now).
    const bool async = pipeline_async && async_pipelines && pack && !r.wire;
    bool not_ready = false;
    // Where pipelines are built whole: a slower one draws for this one (found below), its own looked for when the threads have
    // built some. Each such draw went through the pack's lock and its queues: 2.1 million in a first start of Rise of the Tomb Raider.
    if (!fast_linking && async)
        if (const auto at = linked.find(key); at != linked.end()) {
            if (at->second.seen != batch_builds) {
                if (const VkPipeline p = pack_built(key)) {
                    linked.erase(at);
                    return pipelines[key] = p;
                }
                if (at->second.early)
                    if (const VkPipeline p = pack_built(at->second.early)) at->second.p = pipelines[at->second.early] = p, at->second.early = 0;
                at->second.seen = batch_builds;
            }
            general_draws += at->second.open, stageless_draws += at->second.stageless;
            if (at->second.states) open_given = whole_given = true, open_state = r;
            open_drawn(at->second, key, c);
            return at->second.p;
        }
    if (fast_linking && async) {
        const auto at = linked.find(key);
        if (fast_linking == 1 && (at == linked.end() || at->second.seen != batch_builds)) {
            if (const VkPipeline p = pack_built(key)) {
                pack_note(r, *c.vs, *c.ps);
                return pipelines[key] = p;
            }
            if (at != linked.end()) at->second.seen = batch_builds;
        }
        if (at != linked.end()) {
            ++link_draws;
            if (at->second.open) ++open_draws, stageless_draws += at->second.stageless, open_given = true, open_state = r, open_drawn(at->second, key, c);
            return at->second.p;
        }
        program_asked(*c.vs), program_asked(*c.ps);
        pack_ahead(c, in_pass, rounds); // the whole one queued where the pack does not know it, its halves in front of everything
        pack_note(r, *c.vs, *c.ps);
        if (open_states) {
            // Its program's open one until its own whole one is built.
            const recipe open = open_of(r);
            if (const VkPipeline p = linked_pipeline(open, open.key(), true)) {
                ++link_draws, ++open_draws, stageless_draws += !open.ps;
                open_given = true, open_state = r;
                linked[key] = {p, batch_builds, true, !open.ps};
                return p;
            }
            // Its pixel half alone is there: the interpreter runs its vertices until the other is.
            if (open_mixed) {
                const recipe mixed = mixed_of(open);
                u32 first, count, weight;
                if (const VkPipeline p = linked_pipeline(mixed, mixed.key(), true); p && interp_program(*c.vs, first, count, weight)) {
                    ++link_draws, ++open_draws, ++mixed_draws, stageless_draws += !open.ps;
                    open_given = mixed_given = true, open_state = r;
                    return p;
                }
            }
            ++links_without;
            pipeline_not_ready = true;
            return VK_NULL_HANDLE;
        }
        const bool longer = has_general(*c.ps);
        const recipe any = longer || stands_in() ? general_of(r) : recipe{};
        if (!longer && stands_in()) stand_in_met(r, key, any);
        if (const VkPipeline p = linked_pipeline(r, key, true)) {
            ++link_draws;
            return p;
        }
        // Its general variant (general_mode; stands_in), linked of its halves where they are there; a long program's asked for
        // behind this draw's own.
        if (longer || stands_in()) {
            const u64 any_key = any.key();
            const auto there = linked.find(any_key);
            if (const VkPipeline p = any_key == key ? VK_NULL_HANDLE : there != linked.end() ? there->second.p : linked_pipeline(any, any_key, false)) {
                ++link_draws, ++(longer ? general_draws : stand_in_draws);
                return p;
            }
            if (longer && any_key != key) general_halves(any, *c.vs, *c.ps);
        }
        // The one without early tests draws the same pixels: whole, where it is at hand.
        if (r.depth_export & EARLY_TESTS) {
            recipe plain = r;
            plain.depth_export &= ~EARLY_TESTS;
            const u64 plain_key = plain.key();
            if (const auto found = pipelines.find(plain_key); found != pipelines.end()) return found->second;
            if (const VkPipeline p = pack_built(plain_key)) return pipelines[plain_key] = p;
        }
        ++links_without;
        pipeline_not_ready = true;
        return VK_NULL_HANDLE;
    }
    if (!r.wire) program_asked(*c.vs), program_asked(*c.ps);
    // Its tests early: the pipeline without them draws the same pixels (the tests after the shader). Where that one is at
    // hand (a pack of before the early tests holds it) it draws until its own is built, with no moment's wait for that.
    VkPipeline plain_pipeline = VK_NULL_HANDLE;
    u64 plain_key = 0;
    if (r.depth_export & EARLY_TESTS) {
        recipe plain = r;
        plain.depth_export &= ~EARLY_TESTS;
        plain_key = plain.key();
        if (const auto found = pipelines.find(plain_key); found != pipelines.end()) plain_pipeline = found->second;
    }
    // A long program's general variant: the same pixels too, whatever this draw's guards, conversions and constants.
    const bool with_general = async && general_for(r, c);
    if (async && (with_general || (open_layouts && !open_states))) note_form(*c.vs); // (general_at's, stageless_for's)
    // (One with no pixel stage: its own with its vertex program's form stands in, as a general variant does.)
    const bool stageless = async && !with_general && stageless_for(r, c);
    const bool general = with_general || stageless;
    const recipe any = stageless ? stageless_at(r) : general ? general_at(r) : recipe{};
    const u64 any_key = general ? any.key() : 0;
    const bool any_open = with_general && general_open; // (it takes this draw's state: set_state)
    bool plain_open = false;
    if (general && !plain_pipeline && any_key != key)
        if (const auto found = pipelines.find(any_key); found != pipelines.end()) plain_pipeline = found->second, plain_open = any_open;
    // (Its general variant without the early tests, built for a draw with the alpha test on: the same pixels, until the early one is.)
    bool late_general = false;
    if (with_general && !plain_pipeline && any_key != key && (any.depth_export & general_keeps)) {
        recipe late = any;
        late.depth_export &= ~EARLY_TESTS;
        if (const auto found = pipelines.find(late.key()); found != pipelines.end()) plain_pipeline = found->second, plain_open = any_open, late_general = true;
    }
    // One a compile thread is building is waited for a moment only where the draw would be left out. With the interpreter
    // it is drawn meanwhile: a pipeline takes tens to hundreds of ms to build, so the moment ended without it for nearly
    // every draw, and each draw of a state being built waited one (2 ms asked last 13-16 ms on Windows: five draws of
    // such states a batch held Far Cry 3's first scene at ten pictures a second while its pipelines were built).
    if (const VkPipeline p = pack_take(key, async, not_ready, false, plain_pipeline || interp_mode ? 0 : 2)) {
        if (!r.wire) pack_note(r, *c.vs, *c.ps);
        return pipelines[key] = p;
    }
    if (async && !not_ready) {
        // Unknown to the pack: queued for its threads (the batch's lookahead queues most first).
        pack_ahead(c, in_pass, rounds);
        bool queued = false;
        if (const VkPipeline p = pack_take(key, true, queued)) { // built in the meantime
            pack_note(r, *c.vs, *c.ps);
            return pipelines[key] = p;
        }
        not_ready = queued;
    }
    if (not_ready) {
        // The pack keeps its recipe from now, not from the draw that takes the pipeline: a state drawn for less time than
        // its pipeline takes to build was never taken, and met again unbuilt at every start.
        if (!r.wire) pack_note(r, *c.vs, *c.ps);
        if (plain_pipeline) {
            general_draws += general;
            // (The late one: the early one is asked for, and takes its place when the threads have built some.)
            u64 early_key = 0;
            if (late_general) {
                if (const VkPipeline early = pack_general(any, *c.vs, *c.ps)) plain_pipeline = pipelines[any_key] = early;
                else early_key = any_key;
            }
            linked[key] = {plain_pipeline, batch_builds, general, stageless};
            linked[key].early = early_key;
            if (plain_open) linked[key].states = true, open_given = whole_given = true, open_state = r;
            return plain_pipeline;
        }
        if (r.depth_export & EARLY_TESTS) {
            bool plain_not_ready = false;
            if (const VkPipeline p = pack_take(plain_key, true, plain_not_ready)) return pipelines[plain_key] = p;
        }
        if (general && any_key != key) {
            const u64 likely = interp_mode && !fast_linking ? interp_estimate(c, !pixels_idle(r, c)) : 0;
            // (Built among the spare jobs meanwhile, or asked for in front by pack_ahead: not asked for here.)
            if (const VkPipeline p = general_always ? pack_general(any, *c.vs, *c.ps, false, likely) : pack_built(any_key)) {
                ++general_draws;
                linked[key] = {p, batch_builds, true, stageless};
                if (any_open) linked[key].states = true, open_given = whole_given = true, open_state = r;
                return pipelines[any_key] = p;
            }
            // Its vertex program still to compile: the interpreter's vertex stage beside its pixel program until then (general_mixed).
            if (general_mixed && any_open && !pack_vertex_compiled(any)) {
                const recipe mixed = mixed_of(any);
                const u64 mixed_key = mixed.key();
                VkPipeline p = VK_NULL_HANDLE;
                if (const auto found = pipelines.find(mixed_key); found != pipelines.end()) p = found->second;
                else if ((p = pack_general(mixed, *c.vs, *c.ps, false, likely))) pipelines[mixed_key] = p;
                u32 first, count, weight;
                if (p && interp_program(*c.vs, first, count, weight)) {
                    ++general_draws, ++mixed_draws;
                    open_given = mixed_given = whole_given = true, open_state = r;
                    return p;
                }
            }
        }
        pipeline_not_ready = true;
        return VK_NULL_HANDLE;
    }
    // Built here, the draw waiting: a stall the pack spares the next run.
    const auto start = std::chrono::steady_clock::now();
    const VkShaderModule vs = shader_module(*c.vs, 0, xenos_shader_generator::NO_PARAM_GEN, (r.prim == 8 ? VERTEX_RECTANGLES : 0) | (r.depth_export & GUARDS_KNOWN), {}, r.vs_guards, error),
                         ps = vs ? shader_module(*c.ps, interpolators, param_gen, r.depth_export, r.fetches, r.ps_guards, error) : VK_NULL_HANDLE;
    if (!ps) return VK_NULL_HANDLE;
    formats color{};
    for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) {
        error = "xenos renderer: a render pass could not be made";
        return VK_NULL_HANDLE;
    }
    VkPipeline p{};
    if (fast_linking == 2 && !r.wire) {
        // XBOX360_FAST_LINK=only where the draws build their own (a replay): the same halves, made and linked here.
        const u32 unblended = unblended_of(r);
        VkPipeline halves[2] = {make_part(r, VERTEX_HALF, vs, pass, unblended, pipeline_cache),
                                make_part(r, PIXEL_HALF, draws_pixels(r, unblended) ? ps : VK_NULL_HANDLE, pass, unblended, pipeline_cache)};
        if (halves[0] && halves[1]) p = link_halves(r, pass, unblended, halves[0], halves[1]);
        // (A linked pipeline needs its halves for as long as it is drawn with.)
        own_halves.insert(own_halves.end(), std::begin(halves), std::end(halves));
    } else p = make_pipeline(r, vs, ps, pass, unblended_of(r), pipeline_cache);
    if (!p) {
        error = "xenos renderer: a draw's pipeline could not be made";
        return VK_NULL_HANDLE;
    }
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    ++draw_builds;
    draw_build_ns += ns;
    ++job_now.built, job_now.built_ns += ns;
    draw_build_max_ns = std::max(draw_build_max_ns, ns);
    // Each long one, stamped to set beside a hitch (the core's [xbox360 hitch] lines, a recording).
    if (ns >= 5'000'000 && stall_lines < 2000) {
        ++stall_lines;
        char stamp[16];
        wall_stamp(stamp);
        std::fprintf(stderr, "[xenos] %s a draw built its pipeline %016llx: %.1f ms (%s; vs %zu, ps %zu words)\n", stamp,
                     static_cast<unsigned long long>(key), ns / 1e6,
                     in_pass ? "for a pass of other targets" : !async ? "no background build asked" : "not queued for the pack's threads",
                     c.vs->words.size(), c.ps->words.size());
    }
    if (!r.wire) pack_note(r, *c.vs, *c.ps);
    return pipelines[key] = p;
}
