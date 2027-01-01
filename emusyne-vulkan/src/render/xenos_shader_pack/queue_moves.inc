    // `states_only`: a thread for the interpreter's states alone. The one that has them first builds the draws' pipelines too when
    // it has none, and was in the middle of one (100-300 ms) as a new scene's first draw stood waiting for its state.
    void run(const xenos_renderer &renderer, size_t which, bool states_only = false);
    // A job draws wait for soon: at its queue's front, or behind those already there for that; among those by its weight.
    static void put(std::deque<job> &queue, const job &j, place where) {
        queue.insert(std::find_if(queue.begin(), queue.end(), [&](const job &other) {
            return !other.ahead || (where == place::BEHIND ? other.weight < j.weight : other.weight <= j.weight);
        }), j);
    }
    // A pipeline's weight for so much of the interpreter's time a batch: a program of 200 words takes AMD's Windows driver some
    // 0.15 s, one of 2,500 1.6 s.
    u64 weight_of(const recipe &r, u64 cost) const {
        const auto words = [&](u64 hash) { const auto s = shaders.find(hash); return s == shaders.end() ? size_t{200} : s->second.words.size(); };
        return cost / (50 + words(r.ps) * 5 / 8 + words(r.vs) / 4) + 1;
    }
    // After a batch: the weights of those its draws were interpreted for (`costs`, by key), in order again. One not drawn for a while
    // (another scene's) weighs nothing.
    void weigh(const std::unordered_map<u64, u64> &costs, u64 batch) {
        for (auto &queue : queues) {
            bool moved = false;
            for (job &j : queue) {
                if (!j.ahead) break;
                if (j.interp || j.which == EXPORT) continue;
                const auto c = costs.find(j.key);
                const u64 now = c != costs.end() ? weight_of(j.r, c->second) : batch - j.drawn > 100 ? 0 : j.weight;
                if (c != costs.end()) j.drawn = batch;
                moved |= now != j.weight;
                j.weight = now;
            }
            if (moved)
                std::stable_sort(queue.begin(), queue.end(), [](const job &a, const job &b) { return a.ahead != b.ahead ? a.ahead : a.ahead && a.weight > b.weight; });
        }
    }
    // A job not begun that a draw asks for, or the batch's lookahead (`soon`: where it is not wanted already): to its lane's
    // front, on the faster cores. One of the interpreter's states is no spare job from then on.
    void forward(u64 key, bool interp, bool soon = false, place where = place::FRONT) {
        auto &queue = queue_with(key, interp);
        const auto it = std::find_if(queue.begin(), queue.end(), [&](const job &j) { return j.key == key; });
        if (weighed && it != queue.end() && it->spare && !it->interp) return; // (another draws for it: general_first, the early twins)
        if (it == queue.end() || (it == queue.begin() && !it->interp) || (it->ahead && !it->spare && (soon || weighed || it == queue.begin()))) return;
        job j = *it;
        j.ahead = true;
        if (j.interp) {
            j.spare = false;
            if (states_few || !(j.r.interpolators || j.r.param_gen)) j.weight = ~u64{0}; // (some ms, for every draw of its state)
        }
        queue.erase(it);
        put(queue, j, where);
        changed.notify_all();
    }
    // One of the jobs queued as the pack opened is done with, built or not (the interpreter's states have a count of their own).
    void opened_one(const job &j) {
        if (!j.opening || j.interp) return;
        size_t &left = j.found || j.form ? found_opening : j.which == WHOLE ? whole_opening : j.which == EXPORT ? exports_opening : j.general ? general_opening : halves_opening;
        if (left) --left;
    }
    // A recipe's own half that no draw has asked for.
    static bool own_half(const job &j) { return (j.which == VERTEX_HALF || j.which == PIXEL_HALF) && !j.general && !j.ahead && !j.found && !j.form; }
    bool easy{};      // (arrange)
    u32 easy_asks{};
    // A draw found a half of its pipeline missing (pack_half), one not asked for before.
    void half_asked() {
        if (!easy || ++easy_asks < 8) return;
        easy = false;
        for (auto &q : queues)
            for (job &j : q)
                if (own_half(j)) j.spare = false;
        changed.notify_all();
    }
    // With fast_linking, the order of what an opening pack still has to build. `whole_first` (a frontend holds the machine): the
    // memory exports, the whole pipelines, which need no halves, and the general variants' halves. Else (the machine starts before
    // all is built: "Start now"): the halves of every recipe without its whole pipeline in front, as its draws would wait for them,
    // and the others' let go. Those are spare jobs at first (`easy`): on every thread they had the console's boot animation down to
    // ten pictures a second on a Steam Deck. Its own pipelines are the first of every pack (60 to 80 in fourteen games', a second
    // or two of building), so the first draws that find none are the game's: from then on they are on every thread.
    void arrange(bool whole_first) {
        std::unordered_set<u64> wanted;
        easy = !whole_first, easy_asks = 0;
        if (!whole_first) {
            for (const auto &q : queues)
                for (const job &j : q)
                    if (j.which == WHOLE && !j.interp && pending.count(j.key)) wanted.insert({part_key(j.r, VERTEX_HALF), part_key(j.r, PIXEL_HALF)});
            drop_halves(&wanted);
            for (auto &q : queues)
                for (job &j : q)
                    if (own_half(j) || (j.general && !j.ahead)) j.spare = true;
        }
        const auto rank = [&](const job &j) {
            if (j.ahead || j.which == EXPORT || (j.interp && j.opening)) return 0;
            if (whole_first) return j.which == WHOLE && j.opening ? 1 : j.general ? 2 : 3;
            return wanted.count(j.key) ? 1 : j.general ? 2 : 3;
        };
        for (auto &q : queues) std::stable_sort(q.begin(), q.end(), [&](const job &a, const job &b) { return rank(a) < rank(b); });
    }
    // Every whole pipeline of the pack is built: the recipes' own halves not begun are let go. A new recipe that shares both of its
    // halves with a known one is a variant of a known pair, whose general variant is there: by eleven games' lists not one more
    // draw would have waited without them. On a Steam Deck they were 246 s of work behind Rise of the Tomb Raider, and no draw used one.
    // `but`: those kept.
    void drop_halves(const std::unordered_set<u64> *but = nullptr) {
        for (auto &q : queues)
            std::erase_if(q, [&](const job &j) {
                if (!own_half(j) || (but && but->count(j.key)) || !pending.erase(j.key)) return false;
                halves.erase(j.key); // (asked for again where a draw wants it: pack_half)
                return true;
            });
        halves_opening = 0;
    }
    // A state of the interpreter's not begun, in any lane. Not one of a smaller size where each may be a compile of 100 to 200 ms: a
    // draw would wait behind it for the large one, 2 ms, that this thread is there for.
    bool next_state(size_t &from, size_t &at) const {
        for (from = 0; from < queues.size(); ++from)
            for (at = 0; at < queues[from].size(); ++at)
                if (const job &j = queues[from][at]; j.interp && (states_few || !(j.r.interpolators || j.r.param_gen)) && pending.count(j.key)) return true;
        return false;
    }
    // `own`: whether the module is not kept with the others, the caller's to destroy.
    VkShaderModule module_for(const xenos_renderer &renderer, u64 hash, u32 interpolators, u32 param_gen, u32 depth_export, const fetch_codes &fetches, u64 guards, bool *own = nullptr);
    // The file's bytes, or nothing while it is unchanged; under the lock.
    std::vector<u8> contents();
    void save(VkDevice device, VkPipelineCache worker_cache, u64 stamp, bool caches_too);
