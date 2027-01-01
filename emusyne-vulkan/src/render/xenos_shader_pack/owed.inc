    // The whole pipelines draws asked for, slower ones drawing for them until they are built (rank::SLOWER): the last of `queues`,
    // one for all lanes, where the threads share a cache and draws say what they draw with (open_drawn: open variants with
    // fast_linking; where pipelines are built whole, general variants and twins without early tests). They stood behind the halves
    // of the programs found in memory, thousands of them after a loading, and Rise of the Tomb Raider's menu stayed at 24 pictures a
    // second on a Steam Deck for as long as its player looked at it, the GPU busy all the time: with their own it has a third to
    // spare. Every thread takes from here before any rank::OTHER job, the one missed most (marks, next_slower).
    size_t owed{~size_t{0}};
    // Those of them the driver may have compiled: with the two programs of a pipeline built before, in other state, much of which
    // no compiled shader depends on. It is asked for each as it is queued and as a pipeline of its pair is built, on the condition
    // that nothing has to be compiled; what it has comes back in 0.1 ms, the rest stays where it was. In a first start of Rise of
    // the Tomb Raider 1,000 of the 2,400 took no time to build, and had stood in the queue for 2 to 8 s (a tenth for over 30),
    // open variants drawing for them at twice the GPU's time.
    bool asks_driver{};
    std::unordered_set<u64> pairs_built;
    std::deque<u64> to_ask; // their keys
    static constexpr u8 ASKS = 4;
    u64 asked_driver{}, had{}, ask_ns{}, had_wait_ns{};
    static u64 pair_of(const recipe &r) {
        return module_key(r.vs, 0, xenos_shader_generator::NO_PARAM_GEN, (r.prim == 8 ? VERTEX_RECTANGLES : 0) | (r.depth_export & GUARDS_KNOWN), {}, r.vs_guards) * 31 ^
               module_key(r.ps, r.interpolators, r.param_gen, r.depth_export, r.fetches, r.ps_guards);
    }
    void owed_one(job j) {
        j.used = true;
        if (asks_driver) {
            j.pair = pair_of(j.r);
            if (pairs_built.contains(j.pair)) to_ask.push_back(j.key);
        }
        queues[owed].push_back(std::move(j));
    }
    // A whole pipeline is built: the owed ones of its pair are asked for (again).
    void pair_built(const recipe &r) {
        if (!asks_driver) return;
        const u64 pair = pair_of(r);
        pairs_built.insert(pair);
        for (const job &j : queues[owed])
            if (j.pair == pair && j.asks < ASKS) to_ask.push_back(j.key);
    }
    std::unordered_map<u64, needed_mark> marks; // by key; kept, as linked_one points here
    std::atomic<u64> batch_now{};
    u32 needed_running{}, needed_limit{}; // the threads on rank::SLOWER jobs now; XBOX360_PIPELINE_NEEDED=n (a test's): n at most
    static constexpr u64 NEEDED_BATCHES = 200; // (some 2 s) not drawn for so long: another scene's
    // The one of them to build next: the most of the GPU's time for its own. queues[owed].size(): none is on the screen.
    [[nodiscard]] size_t most_needed() {
        std::deque<job> &q = queues[owed];
        std::erase_if(q, [&](const job &j) { return !pending.count(j.key); });
        const u64 now = batch_now.load(std::memory_order_relaxed);
        size_t best = q.size();
        u64 most = 0;
        for (size_t n = 0; n < q.size(); ++n) {
            const auto m = marks.find(q[n].key);
            if (m == marks.end() || m->second.batch.load(std::memory_order_relaxed) + NEEDED_BATCHES < now) continue;
            if (weighed && std::ranges::any_of(programs_of(q[n]), [&](u64 key) { return key && compiling.contains(key); })) continue; // (next_weighed)
            const u64 weight = weight_of(q[n].r, std::max(m->second.cost.load(std::memory_order_relaxed), m->second.before.load(std::memory_order_relaxed)));
            if (weight > most) best = n, most = weight;
        }
        return best;
    }
    // One the opening pack queued, drawn with an open variant now: to the others.
    void owe(u64 key) {
        if (owed >= queues.size() || !marks.try_emplace(key).second) return;
        for (size_t k = 0; k < owed; ++k)
            for (auto j = queues[k].begin(); j != queues[k].end(); ++j)
                if (j->key == key && j->which == WHOLE && !j->interp && !j->ahead) {
                    opened_one(*j), j->opening = false;
                    owed_one(*j);
                    queues[k].erase(j);
                    return;
                }
    }
    // A draw's own pipeline, a slower one drawing for it: to the queue all lanes share, or in its lane before all of rank::OTHER.
    void used_one(job j) {
        if (owed < queues.size()) return owed_one(std::move(j));
        j.used = true;
        auto &queue = queue_of(j.key, false);
        queue.insert(std::ranges::find_if(queue, [](const job &other) { return rank_of(other) == rank::OTHER; }), std::move(j));
    }
    // A spare job a draw now has nothing but the interpreter for (a pair's general variant, pack_general): rank::MISSING, by its weight.
    void missed(u64 key, u64 weight, u64 batch) {
        auto &queue = queue_with(key, false);
        const auto it = std::find_if(queue.begin(), queue.end(), [&](const job &j) { return j.key == key; });
        if (it == queue.end() || !it->spare || it->ahead) return;
        job j = *it;
        j.ahead = true, j.spare = false, j.weight = weight, j.drawn = batch;
        queue.erase(it);
        put(queue, j, place::FRONT);
        changed.notify_all();
    }
