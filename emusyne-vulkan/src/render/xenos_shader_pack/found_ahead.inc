void xenos_renderer::note_form(const X::shader &vs) {
    if (!open_layouts || !pack || !vs.layout.bound || forms.contains(vs.hash)) return;
    u64 form = vs.layout.hash;
    std::vector<u32> source; // the words of the program this one is, bound with interpolators taken out (open_layout_fits)
    // XBOX360_OPEN_OUTS=0 (tests'): each bound program its own form's, where no stored one has it.
    static const bool fits = !(test_env("XBOX360_OPEN_OUTS") && test_env("XBOX360_OPEN_OUTS")[0] == '0');
    if (vs.layout.coarse) {
        const std::lock_guard guard(early.lock);
        auto &of = early.coarse[vs.layout.coarse];
        if (fits && !early.forms_known.contains(form))
            for (const auto &[other, words] : of)
                if (other != form && X::UCODE::open_layout_fits(vs.words, vs.layout, words)) {
                    form = other, source = words;
                    ++early.forms_fitted;
                    std::erase_if(early.forms_missed, [&](const auto &m) { return m.hash == vs.hash; });
                    break;
                }
        // (Its own words make the form's module then: one for a later program that is this one with more taken out.)
        if (source.empty() && std::ranges::none_of(of, [&](const auto &known) { return known.first == form; })) of.emplace_back(form, vs.words);
    }
    forms.emplace(vs.hash, form);
    const std::lock_guard held(pack->lock);
    pack->ahead_shaders.try_emplace(form, shader_pack::packed_shader{false, source.empty() ? vs.words : std::move(source)});
}

bool xenos_renderer::build_forms_ahead() {
    shader_pack &p = *pack;
    size_t free = 0;
    bool left = false; // (the rest with a later batch)
    // A frontend holds the machine (the disc's programs, behind the progress bar): all there are, counted for the bar, as
    // warm_ahead's. Else FORMS_WAITING at a time.
    bool waits = false;
    {
        const std::lock_guard held(p.lock);
        if (p.queues.empty()) return false;
        waits = p.hurry;
        free = waits ? ~size_t{0} : FORMS_WAITING - std::min(FORMS_WAITING, p.forms_waiting);
    }
    std::vector<std::shared_ptr<X::shader>> some;
    {
        const std::lock_guard guard(early.lock);
        while (!early.forms_new.empty() && some.size() < free) some.push_back(std::move(early.forms_new.back())), early.forms_new.pop_back();
        early.forms_queued += some.size();
        left = !early.forms_new.empty();
    }
    if (some.empty()) return left;
    recipe r{};
    r.color[0] = color_format(0);
    if (const auto &known = target_sets[1]; !known.empty()) r.msaa = known[0].msaa, r.mode = known[0].coverage, r.color = known[0].color;
    r.prim = 4, r.param_gen = xenos_shader_generator::NO_PARAM_GEN;
    r = open_of(r);
    formats color{};
    for (u32 k = 0; k < 4; ++k) color[k] = static_cast<VkFormat>(r.color[k]);
    const VkRenderPass pass = pass_for(color, r.msaa);
    if (!pass) return left;
    const u32 unblended = unblended_of(r);
    const std::lock_guard held(p.lock);
    // (The newest found in front.)
    for (auto vs = some.rbegin(); vs != some.rend(); ++vs) {
        r.vs = (*vs)->layout.hash;
        const u64 key = part_key(r, VERTEX_HALF);
        if (!p.halves.try_emplace(key).second) continue;
        p.pending.insert(key);
        p.ahead_shaders.try_emplace(r.vs, shader_pack::packed_shader{false, (*vs)->words});
        shader_pack::job j{r, key, pass, unblended, false, false, false, true, VERTEX_HALF};
        j.likely = j.form = true;
        if (waits) j.opening = true, ++p.found_opening, ++p.opened_with;
        ++p.forms_waiting;
        auto &queue = p.queue_of(key, false);
        queue.insert(std::find_if(queue.begin(), queue.end(), [](const shader_pack::job &other) { return other.found || other.form || (other.spare && other.which == WHOLE); }), j);
    }
    p.changed.notify_all();
    return left;
}

void xenos_renderer::build_open_ahead() {
    const bool forms_left = open_layouts && build_forms_ahead();
    shader_pack &p = *pack;
    std::vector<recipe> into_new;
    {
        const std::lock_guard guard(early.lock);
        early.fresh.store(false, std::memory_order_relaxed);
        into_new.swap(targets_new);
        for (const auto &program : early.to_build)
            if (!early.again[program.outputs]) wish_open(program);
        early.to_build.clear();
        for (u32 n = 1; n < early.again.size(); ++n) {
            if (!std::exchange(early.again[n], false)) continue;
            // (Those built or queued already are passed over as they come up.)
            std::erase_if(open_wishes, [&](const open_wish &w) { return w.program.outputs == n; });
            std::make_heap(open_wishes.begin(), open_wishes.end());
            for (const auto &program : early.all[n]) wish_open(program);
        }
    }
    u64 queued = 0;
    for (const recipe &into : into_new) {
        formats color{};
        for (u32 i = 0; i < 4; ++i) color[i] = static_cast<VkFormat>(into.color[i]);
        const VkRenderPass pass = pass_for(color, into.msaa);
        if (!pass) continue;
        const auto ask = [&](const recipe &r, part which) {
            const u64 key = part_key(r, which);
            const u32 unblended = unblended_of(r);
            const std::lock_guard held(p.lock);
            if (p.queues.empty() || !p.halves.try_emplace(key).second) return;
            p.pending.insert(key);
            p.queue_of(key, false).push_front({r, key, pass, unblended, true, false, false, false, which});
            ++queued;
        };
        recipe r = into;
        r.param_gen = xenos_shader_generator::NO_PARAM_GEN;
        // Triangles and points: what new effects are drawn as (lines wait for a draw).
        for (const u32 prim : {4u, 1u}) {
            r.prim = prim, r.depth_export = 0;
            if (open_mixed) ask(mixed_of(open_of(r)), VERTEX_HALF);
        }
        r.prim = 4, r.depth_export = EARLY_TESTS;
        if (no_pixel_stage && !r.mode) ask(open_of(r), PIXEL_HALF);
    }
    std::array<u64, 3> by_turn{};
    // A frontend holds the machine (the disc's programs, behind the progress bar): every wish there is, counted for the bar,
    // as warm_ahead's: what is left to the spare threads is built in the middle of play, where the player sees it. Else
    // FOUND_WAITING at a time.
    bool waits = false;
    {
        const std::lock_guard held(p.lock);
        waits = p.hurry;
    }
    for (u32 looked = 0; !open_wishes.empty() && (waits || looked < 8 * FOUND_WAITING); ++looked) {
        const open_wish &wish = open_wishes.front();
        recipe r{};
        r.ps = wish.program.ps->hash, r.interpolators = wish.program.interpolators, r.param_gen = wish.program.param_gen;
        r.prim = 4, r.msaa = wish.into.msaa, r.mode = wish.into.coverage, r.color = wish.into.color;
        r.depth_export = wish.program.ps->program.exports_depth ? 1 : 0;
        r = open_of(r);
        formats color{};
        for (u32 k = 0; k < 4; ++k) color[k] = static_cast<VkFormat>(r.color[k]);
        if (const VkRenderPass pass = pass_for(color, r.msaa)) {
            const u32 unblended = unblended_of(r);
            const u64 key = part_key(r, PIXEL_HALF);
            const std::lock_guard held(p.lock);
            if (wish.program.pass > p.found_scan) p.found_scan = wish.program.pass, p.found_newest = 0;
            // (The long ones all, however many wait: in front of every other found.)
            const bool first = wish.is_long() && wish.when == LIKELIEST;
            const u64 rank = wish.program.pass | (first ? 1ull << 63 : 0);
            if (p.queues.empty() || (!waits && !first && (wish.program.pass == p.found_scan ? p.found_newest : p.found_waiting) >= FOUND_WAITING)) break;
            if (p.halves.try_emplace(key).second) {
                p.pending.insert(key);
                // (Its words where a draw that asks for the half looks for them: pack_half. Not in the pack's file, no draw had it.)
                p.ahead_shaders.try_emplace(r.ps, shader_pack::packed_shader{true, wish.program.ps->words});
                // Behind what draws wait for, in front of those an earlier pass found and of the whole pipelines built behind the game.
                auto &queue = p.queue_of(key, false);
                queue.insert(std::find_if(queue.begin(), queue.end(), [&](const shader_pack::job &j) { return (wish.when == LIKELIEST && j.found && j.scan < rank) || (j.spare && j.which == WHOLE); }),
                             {r, key, pass, unblended, false, false, waits, true, PIXEL_HALF, false, true, rank, wish.when == LIKELIEST});
                ++p.found_waiting, ++queued, ++by_turn[wish.when];
                if (waits) ++p.found_opening, ++p.opened_with;
                p.found_newest += rank == p.found_scan;
            }
        }
        std::pop_heap(open_wishes.begin(), open_wishes.end());
        open_wishes.pop_back();
    }
    // (Looked at again with the next batch; not by programs_found's thread alone.)
    if (!open_wishes.empty() || forms_left) early.fresh.store(true, std::memory_order_release);
    if (!queued) return;
    p.changed.notify_all();
    const std::lock_guard guard(early.lock);
    early.queued += queued;
    for (size_t k = 0; k < by_turn.size(); ++k) early.queued_in[k] += by_turn[k];
}

// The memory exports found in the game's memory or on its disc: the first batch with one would build it itself, as nothing stands
// in for it (0.85 and 0.28 s in Rise of the Tomb Raider without a pack, on a Steam Deck). No draw has asked for them: rank::OTHER,
// put as the other programs found are. Put as what draws wait for, they held every thread in front of the draws that had nothing
// to draw with: Far Cry 3's executables hold 137, 5.3 s each on AMD's Windows driver, and its logos and menu came at 8 pictures
// a second for 65 s of a first start, the interpreter drawing them.
void xenos_renderer::build_exports_ahead() {
    std::vector<std::shared_ptr<X::shader>> some;
    {
        const std::lock_guard guard(early.lock);
        some.swap(early.exports);
    }
    u64 queued = 0;
    shader_pack &p = *pack;
    for (const auto &vs : some) {
        const u64 key = export_key(vs->hash);
        if (export_pipelines.count(vs->hash)) continue;
        const std::lock_guard held(p.lock);
        // (Those of the pack's file were queued as it opened.)
        if (p.queues.empty() || p.shaders.count(vs->hash) || p.building.count(key) || p.built.count(key) || !p.pending.insert(key).second) continue;
        p.ahead_shaders.try_emplace(vs->hash, shader_pack::packed_shader{false, vs->words});
        recipe r{};
        r.vs = vs->hash;
        shader_pack::job j{r, key, VK_NULL_HANDLE, 0, false, false, false, true, EXPORT};
        auto &queue = p.queue_of(key, false);
        queue.insert(std::ranges::find_if(queue, [](const shader_pack::job &other) { return shader_pack::rank_of(other) == shader_pack::rank::OTHER && !other.interp; }), j);
        ++queued;
    }
    if (!queued) return;
    p.changed.notify_all();
    const std::lock_guard guard(early.lock);
    early.exports_queued += queued;
}
