    enum class result { done, end_before, end_after, follow, back };

    const layout &L;
    const trace &t;
    const bool sf, free;
    const bool wakes; // a store-conditional that stored calls PPC::store_wake
    held_workspace holding;
    workspace &w = *holding.at;
    assembler &a = w.a;
    state s;

    // From the passes before: each segment's instructions, where each key is used (workspace::at), the guard page.
    std::vector<u32> counts;
    bool have_uses{}, uses_fp{}, uses_vec{}, fp_used{}, vec_used{}, went_back{}, final{}, peel{};
    u32 length{};
    guard page{G_EVENT};
    bool unit_guards{}, fp_on{}, vec_on{}, vec_moves{}; // the units' guards before their first instruction (UNIT_GUARD), those stored so far
    bool guarded{};

    // The loop's repeating round: the state at its head (w.loop).
    int round{};
    label head_at;
    bool again{}, weaken_all{};

    // A region's (trace::flow): its blocks' states, how many ways come to each, their first instructions; whether the code just
    // made runs into the next block.
    const bool region;
    chunks<join, 16> &joins = w.joins;
    std::vector<u16> ways;
    std::vector<u32> starts;
    bool falls{};
    std::vector<std::pair<u32, u32>> ways_in; // the ways in where calls return: their blocks, and where their code is

    // Where it is.
    u32 seg{}, now{}, ended_at{};
    u64 cia{};
    bool has_follow{}, loop_back{};
    u64 follow_ea{}, trace_start{};
    io_spec cur_spec{};
    std::vector<native_block::segment> segs;
    u32 n{};
    std::vector<u8> &sites = w.sites;
    std::vector<native_block::link> links;
    bool linking{};

    u16 locked{}, vlocked{};
    u32 stamp{};
    std::array<u32, KEYS + VKEYS> stamps{};

    chunks<cold, 32> &colds = w.colds;
    chunks<label, 64> &labels = w.labels;
    chunks<state, 8> &kept = w.kept;
    cold &unkept = w.unkept;

    // The segment whose base the window is (window_segment.h), 0 none: in 32-bit mode, where every address is a 32-bit sum.
    const u8 segment;

    tier(const layout &l, const trace &tr, bool mode64, bool free_layout)
        : L(l), t(tr), sf(mode64), free(free_layout), wakes(tr.sites_into ? tr.wakes : PPC::store_wake_mask != nullptr), region(!tr.flow.empty()), segment(mode64 || tr.keyed ? u8{0} : static_cast<u8>(g_window_segment)) {
        if (!t.first) w.met.clear(), w.last.fill(0);
        w.loop.forget();
        if (!region) return;
        ways.assign(t.flow.size(), 0), ways[0] = 1;
        joins.clear(), w.depths.clear();
        for (const block_flow &f : t.flow) {
            joins.add().forget();
            for (const i32 to : {f.taken, f.next})
                if (to >= 0) ++ways[static_cast<size_t>(to)];
        }
        for (size_t i = 1; i < t.flow.size(); ++i) ways[i] += t.flow[i].entry;
    }
