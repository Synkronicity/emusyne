    std::vector<std::deque<job>> queues;
    // The compile threads' lanes, by key (`lanes` of them); after them, with the interpreter on, one of
    // the interpreter's states alone (few, ~1 ms each once Metal has compiled them), so a draw waits
    // for one a moment rather than behind ~1 s builds of translated pipelines.
    size_t lanes{};
    std::deque<job> &queue_of(u64 key, bool interp) { return interp ? queues[lanes] : queues[key % lanes]; }
    // The lane a job not begun waits in (the interpreter's states of an opening pack go to every lane).
    std::deque<job> &queue_with(u64 key, bool interp) {
        for (auto &q : queues)
            if (std::any_of(q.begin(), q.end(), [&](const job &j) { return j.key == key; })) return q;
        return queue_of(key, interp);
    }
    u32 interp_waiting{}; // the interpreter's states queued as the pack opened, not built yet
    // Jobs begun elsewhere (a draw built its own; one the driver had) leave their queue's front.
    void drop_begun() {
        for (auto &q : queues)
            while (!q.empty() && !pending.count(q.front().key)) q.pop_front();
    }
    // rank::MISSING at a lane's front (put, forward): this thread's own, or any lane's where all share one cache (a pipeline's driver
    // cache is its thread's else). None: queues.size().
    size_t next_missing(size_t which) const {
        const auto first = [&](size_t k) { return k != owed && !queues[k].empty() && rank_of(queues[k].front()) == rank::MISSING; };
        if (first(which)) return which;
        for (size_t k = 0; shared_cache && k < queues.size(); ++k)
            if (first(k)) return k;
        return queues.size();
    }
    // rank::SLOWER: of the queue all lanes share, the one on the screen that costs the GPU most; without that queue, the first in
    // the lanes this thread takes from, where they stand before all of rank::OTHER (used_one, forward). None of a program another
    // thread compiles this moment (next_weighed).
    bool next_slower(size_t which, size_t &from, size_t &at) {
        if ((needed_limit && needed_running >= needed_limit) || (!hurry && spare_full())) return false;
        if (owed < queues.size()) {
            from = owed, at = most_needed();
            return at < queues[owed].size();
        }
        const auto free_now = [&](const job &j) {
            return !weighed || std::ranges::none_of(programs_of(j), [&](u64 key) { return key && compiling.contains(key); });
        };
        for (size_t k = shared_cache ? 0 : which, end = shared_cache ? queues.size() : which + 1; k < end; ++k)
            for (size_t n = 0; n < queues[k].size() && (queues[k][n].interp || rank_of(queues[k][n]) != rank::OTHER); ++n)
                if (const job &j = queues[k][n]; rank_of(j) == rank::SLOWER && pending.count(j.key) && free_now(j)) {
                    from = k, at = n;
                    return true;
                }
        return false;
    }
    // rank::OTHER: the queue to take the next from. A program found in memory first, where those are compiled for the driver's cache
    // alone (warm_ahead); then this thread's own, or, where all share one cache, the longest: with a queue each by the keys, a few
    // slow shaders held theirs while the other threads ran dry (three of seven busy, over a game's list). The pipelines of
    // rank::SLOWER on no screen now (most_needed) behind all others. None: queues.size().
    size_t next_other(size_t which) {
        if (weighed && shared_cache)
            for (size_t k = 0; k < queues.size(); ++k)
                if (!queues[k].empty() && queues[k].front().warms) return k;
        if (!shared_cache) return queues[which].empty() ? queues.size() : which;
        size_t longest = queues.size();
        for (size_t k = 0; k < queues.size(); ++k) {
            if (queues[k].empty() || k == owed) continue;
            if (longest == queues.size() || queues[k].size() > queues[longest].size()) longest = k;
        }
        if (queues[which].empty() && longest == queues.size() && owed < queues.size() && !queues[owed].empty()) return owed;
        const size_t next = queues[which].empty() ? longest : which;
        // The interpreter's states nobody asked for (left by a start that did not wait) behind the halves of the programs found in
        // memory: theirs is the longest queue, and the one thread for spare jobs was on them nearly all the time.
        if (next < queues.size() && queues[next].front().interp && queues[next].front().spare)
            for (size_t k = 0; k < queues.size(); ++k)
                if (!queues[k].empty() && queues[k].front().found) return k;
        return next;
    }
