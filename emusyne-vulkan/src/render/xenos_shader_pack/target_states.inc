void xenos_renderer::note_long_state(const recipe &r, u32 outputs) {
    if (r.wire || !r.color[0]) return;
    recipe state = general_of(r);
    state.ps = state.vs = 0, state.interpolators = state.param_gen = 0, state.depth_export = 0;
    if (!long_states_of[r.color[1] != 0].best) early.fresh.store(true, std::memory_order_release); // (those that waited for one)
    const u64 key = state.key();
    targets_most = std::max<u32>(targets_most, (r.color[0] != 0) + (r.color[1] != 0) + (r.color[2] != 0) + (r.color[3] != 0));
    for (long_states *of : {&long_states_of[r.color[1] != 0], &states_writing[std::clamp<u32>(outputs, 1, 4) - 1]}) {
        auto &[times, like] = of->seen.try_emplace(key, 0u, r).first->second;
        if (++times >= (of->seen.count(of->best) ? of->seen[of->best].first : 0)) of->best = key;
    }
}

void xenos_renderer::note_targets(const recipe &r, u32 outputs) {
    if (r.wire) return;
    recipe into{};
    into.msaa = r.msaa, into.color = r.color, into.mode = r.mode & 8;
    if (targets_met.insert(into.key()).second) {
        const std::lock_guard guard(early.lock);
        targets_new.push_back(into);
        early.fresh.store(true, std::memory_order_release);
    }
    if (!r.color[0] || !open_of(r).ps) return; // (no program of it is built for these)
    std::vector<target_set> &sets = target_sets[outputs];
    size_t at = 0;
    while (at < sets.size() && (sets[at].msaa != r.msaa || sets[at].coverage != (r.mode & 8) || sets[at].color != r.color)) ++at;
    if (at == sets.size()) sets.push_back({r.msaa, r.mode & 8, r.color, 0});
    const bool before = at < SETS_AHEAD && sets[at].times;
    ++sets[at].times;
    for (; at && sets[at].times > sets[at - 1].times; --at) std::swap(sets[at], sets[at - 1]);
    if (before || at >= SETS_AHEAD) return;
    const std::lock_guard guard(early.lock);
    early.again[outputs] = true;
    early.fresh.store(true, std::memory_order_release);
}

void xenos_renderer::wish_open(const early_programs::program &program) {
    const std::vector<target_set> &known = target_sets[program.outputs];
    target_set usual{};
    for (u32 i = 0; i < program.outputs; ++i) usual.color[i] = color_format(0);
    for (size_t i = 0; i < std::max<size_t>(1, std::min(SETS_AHEAD, known.size())); ++i) {
        const target_set &into = known.empty() ? usual : known[i];
        const auto alike = [&](const target_set &s) { return vk->dynamic_samples || (s.msaa == into.msaa && s.coverage == into.coverage); };
        const turn when = !i ? LIKELIEST : std::any_of(known.begin(), known.begin() + static_cast<std::ptrdiff_t>(i), alike) ? OTHER_FORMATS : OTHER_SAMPLES;
        open_wishes.push_back({when, static_cast<u32>(program.ps->program.steps.size()), program, into});
        std::push_heap(open_wishes.begin(), open_wishes.end());
    }
}
