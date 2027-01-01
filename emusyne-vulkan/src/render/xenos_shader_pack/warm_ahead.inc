// Where pipelines are built whole: each found program's general variant compiled in the state long programs, else all, are drawn in
// most, beside that one's vertex program, and let go. AMD's Windows compiler keeps each program's code by itself: a pipeline whose two
// programs it has had took 1.8 ms at the median in a first start of Rise of the Tomb Raider, one with a new pixel program 210. The
// newest found first, as the game is about to draw with them, and a few at a time in the queues: spare jobs, behind every pipeline a
// draw has asked for (shader_pack::rank).
void xenos_renderer::warm_ahead() {
    shader_pack &p = *pack;
    static constexpr size_t AT_ONCE = 12;
    // The machine has not started (the disc's programs, behind the progress bar): all there are, counted for the bar.
    bool waits = !machine_draws;
    {
        const std::lock_guard held(p.lock);
        waits |= p.hurry;
        if (p.queues.empty() || (!waits && p.warming >= AT_ONCE)) return;
    }
    // No state a program may be drawn in is known before the first draw: a target for each it writes then, and a vertex program
    // of the disc beside it.
    const bool seen = long_states_of[0].best || long_states_of[1].best;
    std::vector<early_programs::program> some;
    std::vector<std::shared_ptr<X::shader>> laid; // the vertex programs found, each form once (open_layouts)
    std::vector<u64> beside;                      // before any state is known: the vertex program beside each of `some`
    {
        const std::lock_guard guard(early.lock);
        // (Before the first draw a form is a vertex program to stand beside; after it, a job of its own below.)
        while (!early.forms_new.empty() && (!seen || laid.size() < AT_ONCE)) {
            laid.push_back(std::move(early.forms_new.back())), early.forms_new.pop_back();
            if (!seen) early.beside.push_back(laid.back()->layout.hash);
        }
        early.forms_queued += laid.size();
        if (!seen && early.beside.empty()) return;
        while (!early.to_build.empty() && (waits || some.size() + laid.size() < AT_ONCE)) {
            if (!early.asked.contains(early.to_build.back().ps->hash)) some.push_back(std::move(early.to_build.back()));
            early.to_build.pop_back();
        }
        if (!seen) {
            // Each vertex program once at least: those that stood beside none yet first, then all in turn.
            for (size_t n = 0; n < some.size(); ++n)
                beside.push_back(early.beside[early.beside_warmed < early.beside.size() ? early.beside_warmed++ : early.beside_next++ % early.beside.size()]);
            if (!some.empty()) early.beside_ps = some.back(), early.beside_has = true;
            if (early.beside_has)
                // (Those left stand beside the pixel program last queued: its code the driver has, or soon.)
                for (; early.beside_warmed < early.beside.size(); ++early.beside_warmed) beside.push_back(early.beside[early.beside_warmed]), some.push_back(early.beside_ps);
        } else if (!early.beside.empty())
            // (One read from the disc after the first draw is warmed as before it: `placed` below.)
            for (const auto &program : some) beside.push_back(program.disc ? early.beside[early.beside_next++ % early.beside.size()] : 0);
        if (early.to_build.empty() && early.forms_new.empty()) early.fresh.store(false, std::memory_order_relaxed);
    }
    if (!seen && !laid.empty()) {
        const std::lock_guard held(p.lock);
        for (const auto &vs : laid) p.ahead_shaders.try_emplace(vs->layout.hash, shader_pack::packed_shader{false, vs->words});
        laid.clear();
    }
    // Each form once with no pixel stage as well, for the draws that show nothing of their pixel program (stageless_at): a
    // vertex program's code is another with nothing behind it. Queued behind the loops below (theirs is the pack's lock).
    std::vector<recipe> bare;
    const auto bare_too = [&](recipe s) {
        if (!inputs_kept || !no_pixel_stage || !open_layouts || open_states || !s.vs || !stageless_warmed.insert(s.vs).second) return;
        s.mask = 0, s.depth_export = EARLY_TESTS;
        bare.push_back(s);
    };
    // And once as a rectangle list's (general_at): that vertex module is another.
    const auto rectangles_too = [&](recipe s) {
        if (!open_rectangles || !s.vs || !rectangles_warmed.insert(s.vs).second) return;
        s.prim = 8;
        bare.push_back(s);
    };
    // After the first draw, the vertex programs found (open_layouts), each form once: its module with the layout open, in a
    // pipeline of the state drawn most so far with that state's own pixel program, whose code the driver has: the vertex stage
    // is all that is compiled. The general variant of every pair with a program of that form has that module (general_at).
    for (const auto &vs : laid) {
        const long_states &of = long_states_of[long_states_of[0].best ? 0 : 1];
        recipe r = general_whole(of.seen.at(of.best).second);
        r.vs = vs->layout.hash;
        if (r.prim == 8) r.prim = 4; // (a rectangle's vertex module is another)
        bare_too(r), rectangles_too(r);
        formats color{};
        for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
        const VkRenderPass pass = pass_for(color, r.msaa);
        if (!pass) continue;
        const u32 unblended = unblended_of(r);
        const u64 key = (r.key() ^ 0x7761726du) * 0x100000001b3ull;
        const std::lock_guard held(p.lock);
        if (p.queues.empty() || !p.pending.insert(key).second) continue;
        p.ahead_shaders.try_emplace(r.vs, shader_pack::packed_shader{false, vs->words});
        shader_pack::job j{r, key, pass, unblended, false, false, false, true};
        j.warms = true;
        auto &queue = p.queue_of(key, false);
        queue.insert(std::ranges::find_if(queue, [](const shader_pack::job &other) { return shader_pack::rank_of(other) == shader_pack::rank::OTHER && !other.interp; }), j);
        ++p.warming;
        p.changed.notify_all();
    }
    for (size_t at = 0; at < some.size(); ++at) {
        const auto &program = some[at];
        // In the state programs that write as many targets are drawn in most; one that writes several, in the state with several
        // targets such are drawn in most. Where none was yet, in that of the others with its own number of targets, at most as many
        // as any state had. (Far Cry 3's 356 programs for its world write four and are drawn into three. While it loads, two of them
        // are drawn into one target, and others into a set of three. Compiled for one target or for four, 115 of the 362 programs
        // its first scene drew were compiled again in full, 38 of the 110 s of its six threads' work there; its first 30 s showed
        // 294 to 355 pictures, 430 to 469 with them compiled for three, 669 at a second start.)
        const u32 outputs = std::clamp<u32>(program.outputs, 1, 4);
        const long_states &same = states_writing[outputs - 1], &other = long_states_of[long_states_of[0].best ? 0 : 1];
        // (A program of the disc that the game has not loaded: no state drawn so far is one of its own. The executable of Rise of
        // the Tomb Raider, read as the console's start-up pictures ran: its 472 pixel programs compiled for those pictures' target,
        // and the first scene's again at their draws, for the target of another export group the game draws them into.)
        const bool placed = seen && !program.disc;
        const recipe *like = !placed ? nullptr : outputs > 1 ? several_of(same) : same.best ? &same.seen.at(same.best).second : nullptr;
        recipe plain{};
        if (!placed) {
            // (As build_ahead's: a program that writes one target mostly draws a scene's picture, one that writes several its parts.)
            plain.prim = 4, plain.mode = 2, plain.color[0] = color_format(outputs > 1 ? 0 : 3);
            plain.blend = {0x00010001, 0x00010001, 0x00010001, 0x00010001};
            plain.vs = at < beside.size() ? beside[at] : 0;
            if (!plain.vs) continue;
        }
        recipe r = general_of(like ? *like : placed ? other.seen.at(other.best).second : plain);
        if (!like) {
            const u32 targets = targets_most > 1 ? std::min(outputs, targets_most) : outputs;
            for (u32 i = 0; i < 4; ++i) r.color[i] = i < targets ? r.color[0] : 0;
            r.mask = (1u << 4 * targets) - 1;
        }
        r.ps = program.ps->hash, r.interpolators = program.interpolators, r.param_gen = program.param_gen;
        r.depth_export = (program.ps->program.exports_depth ? 1u : 0u) | (inputs_kept ? INPUTS_KEPT : 0u);
        // (With the early tests where its draws can have them: the alpha test, which takes them away, is the draw's.)
        if (general_keeps && writes_colour(r) && early_possible(r.depth_export, r.mode, program.ps->kills)) r.depth_export |= EARLY_TESTS;
        if (!placed) bare_too(r), rectangles_too(r); // (its vertex program is a form then)
        general_opened(r); // (the pipeline a draw's general variant is: its state the draw's)
        // The interpreter's vertex stage beside such a pixel program, once for each of its two kinds (general_mixed).
        for (const u32 prim : {4u, 8u})
            if (general_mixed && !std::exchange(mixed_warmed[prim == 8], true)) {
                recipe mixed = mixed_of(r);
                mixed.prim = prim;
                bare.push_back(mixed);
            }
        const auto queued = [&](const recipe &r) {
            formats color{};
            for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
            const VkRenderPass pass = pass_for(color, r.msaa);
            if (!pass) return;
            const u32 unblended = unblended_of(r);
            const u64 key = (r.key() ^ 0x7761726du) * 0x100000001b3ull; // (its own: a draw that asks for the pipeline itself does not wait for this one's turn)
            const std::lock_guard held(p.lock);
            if (p.queues.empty() || !p.pending.insert(key).second) return;
            p.ahead_shaders.try_emplace(r.ps, shader_pack::packed_shader{true, program.ps->words});
            shader_pack::job j{r, key, pass, unblended, false, false, false, true};
            j.warms = true;
            auto &queue = p.queue_of(key, false);
            queue.insert(std::ranges::find_if(queue, [](const shader_pack::job &other) { return shader_pack::rank_of(other) == shader_pack::rank::OTHER && !other.interp; }), j);
            ++p.warming, ++disc_queued;
            if (waits) ++p.opened_with;
            p.changed.notify_all();
        };
        queued(r);
        // And before any state is known, once more with its first target a k_8_8_8_8_GAMMA's (color_format): the target games draw
        // their scenes into, of another group of export_group where it is held as 16 bits (gamma_as_linear), so its pixel code is
        // compiled again. (The first picture of Rise of the Tomb Raider's first scene: its twelve programs that fill such a target
        // and a second one, compiled for two of the other group, took 93 to 174 ms each at their draws, and the interpreter
        // 0.56 s of the GPU for those draws meanwhile.)
        if (const u32 gamma = color_format(1); !placed && export_group(gamma) != export_group(r.color[0])) {
            recipe second = r;
            second.color[0] = gamma;
            queued(second);
        }
        // And one that writes several targets for every smaller number of them too: games draw such programs into fewer than they
        // write, and the pixel code is compiled anew for the number of targets. (Far Cry 3's first start with its disc's 5,893
        // programs compiled before it: 820 write four targets, and of the 98 pipelines that took 50 ms and more at its first
        // scene's draws, 13.9 s of the compile threads, 80 were such programs drawn into three targets, 12.3 s, and 3 into one.)
        if (!placed && !like)
            for (u32 targets = outputs - 1; targets; --targets) {
                if (r.color[targets] == 0) continue;
                recipe fewer = r;
                for (u32 i = targets; i < 4; ++i) fewer.color[i] = 0;
                if (fewer.mask != 0xffff) fewer.mask = (1u << 4 * targets) - 1;
                queued(fewer);
            }
    }
    for (const recipe &s : bare) {
        formats color{};
        for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(s.color[i]);
        const VkRenderPass pass = pass_for(color, s.msaa);
        if (!pass) continue;
        const u32 unblended = unblended_of(s);
        const bool no_pixels = !draws_pixels(s, unblended);
        if (s.vs && s.prim != 8 && !no_pixels) continue;
        const u64 key = (s.key() ^ 0x7761726du) * 0x100000001b3ull;
        const std::lock_guard held(p.lock);
        if (p.queues.empty() || !p.pending.insert(key).second) continue;
        shader_pack::job j{s, key, pass, unblended, false, false, false, true};
        j.warms = true, j.stageless = no_pixels;
        auto &queue = p.queue_of(key, false);
        queue.insert(std::ranges::find_if(queue, [](const shader_pack::job &other) { return shader_pack::rank_of(other) == shader_pack::rank::OTHER && !other.interp; }), j);
        ++p.warming, ++bare_queued;
        if (waits) ++p.opened_with;
        p.changed.notify_all();
    }
}

void xenos_renderer::build_ahead() {
    if (!early.fresh.load(std::memory_order_acquire) || !pack) return;
    static const bool on = wants_programs();
    if (on) build_exports_ahead();
    if (open_states && on) return build_open_ahead();
    if (general_first && on) return warm_ahead();
    shader_pack &p = *pack;
    std::vector<decltype(early.to_build)::value_type> some;
    {
        const std::lock_guard guard(early.lock);
        early.fresh.store(false, std::memory_order_relaxed);
        if (!on) return early.to_build.clear();
        // A few a batch, and without fast_linking only once a state they may be drawn in is known: a whole pipeline has it, and a
        // vertex program beside.
        std::erase_if(early.to_build, [&](const auto &program) {
            if (some.size() >= 16 || (!fast_linking && !long_states_of[program.several()].best)) return false;
            some.push_back(program);
            return true;
        });
        if (some.size() >= 16) early.fresh.store(true, std::memory_order_relaxed);
    }
    for (const auto &program : some) {
        const long_states &of = long_states_of[program.several()];
        recipe r{};
        if (of.best) r = of.seen.at(of.best).second;
        else {
            r.prim = 4, r.mode = 2, r.mask = program.several() ? 0xfff : 0xf, r.color[0] = color_format(program.several() ? 0 : 3);
            if (program.several()) r.color[1] = r.color[2] = r.color[0];
            r.blend = {0x00010001, 0x00010001, 0x00010001, 0x00010001};
        }
        r = general_of(r);
        r.ps = program.ps->hash, r.interpolators = program.interpolators, r.param_gen = program.param_gen;
        r.depth_export = program.ps->program.exports_depth ? 1 : 0;
        if (general_keeps && writes_colour(r) && early_possible(r.depth_export, r.mode, program.ps->kills)) r.depth_export |= EARLY_TESTS;
        formats color{};
        for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(r.color[i]);
        const VkRenderPass pass = pass_for(color, r.msaa);
        if (!pass) continue;
        const u32 unblended = unblended_of(r);
        const part which = fast_linking ? PIXEL_HALF : WHOLE;
        const u64 key = fast_linking ? part_key(r, which) : r.key();
        {
            const std::lock_guard held(p.lock);
            if (p.queues.empty() || p.known.count(r.key()) || p.building.count(key) || p.built.count(key)) continue;
            if (fast_linking && !p.halves.try_emplace(key).second) continue;
            if (!p.pending.insert(key).second) continue;
            p.ahead_shaders.try_emplace(r.ps, shader_pack::packed_shader{true, program.ps->words});
            p.queue_of(key, false).push_back({r, key, pass, unblended, false, false, false, true, which});
        }
        const std::lock_guard guard(early.lock);
        ++early.queued;
        early.keys.insert(key);
    }
    p.changed.notify_all();
}
