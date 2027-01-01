    // The programs a thread compiles for the first time now, and those that have been, by the module of each (whole pipelines'): another
    // pipeline with one of them waits for its code and is some ms then. The same program for three states of a new scene, on three
    // threads at once, was compiled three times: 64 of 196 s of work in a first start of Rise of the Tomb Raider.
    std::unordered_set<u64> compiling, compiled;
    // A pixel program's code as the driver has it: by its module, the targets it writes, each one's group of formats and its
    // write mask (export_group). And the general variants queued whose two programs it has so (xenos_renderer::pack_settle).
    std::unordered_set<u64> compiled_for, quick;
    static constexpr u64 QUICK = ~u64{}; // such a job's weight: before all others a draw has nothing for
    // Threads kept for those: some ms each, and their batch waits for them, while the other threads are on compiles of hundreds
    // of ms. (The first batch of Rise of the Tomb Raider's opening film asked for 41: all seven threads were on jobs of 270 to
    // 530 ms, the first of the 41 was begun 56 ms later, and the batch was the interpreter's, a pause of 0.8 s.) From the first
    // such job on, while the game loads as well: a scene's first picture comes out of a loading screen, when every thread not kept
    // is on a draw's replacement (SPARE_LOADING_WHOLE). (With one thread kept while it loaded, the first batch of that film
    // waited 262 ms for 44 of them, the next 198 ms for 41.) Not while the machine waits for the threads (hurry).
    // XBOX360_QUICK_THREADS=n (a test's): n of them, 0 none.
    u32 quick_threads{};
    bool quick_seen{};
    [[nodiscard]] bool kept_for_quick(size_t which) const { return quick_seen && !hurry && which >= 1 && which <= quick_threads; }
    bool next_quick(size_t &from, size_t &at) const {
        for (size_t k = 0; k < queues.size(); ++k)
            for (size_t n = 0; n < queues[k].size() && queues[k][n].ahead; ++n)
                if (queues[k][n].weight == QUICK && pending.count(queues[k][n].key)) {
                    from = k, at = n;
                    return true;
                }
        return false;
    }
    static u64 code_of(const recipe &r) {
        u64 code = module_key(r.ps, r.interpolators, r.param_gen, r.depth_export, r.fetches, r.ps_guards);
        for (u32 i = 0; i < 4; ++i) code = (code ^ (r.color[i] ? export_group(r.color[i]) << 4 | ((r.mask >> 4 * i) & 0xf) : 0)) * 0x100000001b3ull;
        return code | 1;
    }
    static std::array<u64, 2> programs_of(const job &j) {
        if (j.which != WHOLE) return {};
        const recipe &r = j.r;
        // (No pixel stage: the vertex program's code with nothing behind it, one of its own; and no pixel program's.)
        if (j.stageless && !j.interp) return {0, r.vs ? module_key(r.vs, r.prim == 8, 2, r.depth_export & GUARDS_KNOWN, {}, r.vs_guards) : 0};
        // The interpreter's: its vertex shader's size, and its pixel shader's with what that is compiled for.
        if (j.interp) {
            u64 pixel = 0xcbf29ce484222325ull;
            for (const u32 v : {r.param_gen, r.depth_export, export_group(r.color[0]), export_group(r.color[1]), export_group(r.color[2]), export_group(r.color[3])}) pixel = (pixel ^ v) * 0x100000001b3ull;
            return {u64{0x56530000u} << 32 | (r.prim == 8 ? 8 : r.interpolators) + 1, pixel | 1};
        }
        return {r.ps ? module_key(r.ps, r.interpolators, r.param_gen, r.depth_export, r.fetches, r.ps_guards) : 0,
                // (Beside a pixel program that reads every interpolator, INPUTS_KEPT, it is one code; beside others, theirs each.)
                r.vs ? module_key(r.vs, r.prim == 8, r.depth_export & INPUTS_KEPT ? 1 : 0, r.depth_export & GUARDS_KNOWN, {}, r.vs_guards)
                     : r.ps ? mixed_vertex(r.prim == 8) : 0};
    }
    // The interpreter's vertex stage beside a general variant's pixel program (xenos_renderer::general_mixed): one code, or the
    // rectangles' one.
    static u64 mixed_vertex(bool rectangles) { return u64{0x56534d58u} << 32 | (rectangles ? 9 : 1); }
    // The job of most weight that draws wait for and no other thread is on a program of. WAIT: there are some, all such.
    enum class pick : u8 { NONE, TAKE, WAIT };
    pick next_weighed(size_t which, size_t &from, size_t &at) const {
        const job *best = nullptr;
        bool any = false;
        for (size_t k = 0; k < queues.size(); ++k)
            for (size_t n = 0; n < queues[k].size() && queues[k][n].ahead; ++n) {
                const job &j = queues[k][n];
                if (!pending.count(j.key)) continue;
                any = true;
                if (best && (j.weight < best->weight || (j.weight == best->weight && k != which))) break;
                if (std::ranges::any_of(programs_of(j), [&](u64 key) { return key && compiling.contains(key); })) continue;
                best = &j, from = k, at = n;
                break;
            }
        return best ? pick::TAKE : any ? pick::WAIT : pick::NONE;
    }
    // The same of those the machine waits for before it starts (interp_waiting), in their order.
    pick next_opening(size_t &from, size_t &at) const {
        bool any = false;
        for (size_t k = 0; k < queues.size(); ++k)
            for (size_t n = 0; n < queues[k].size(); ++n) {
                const job &j = queues[k][n];
                if (!j.opening || !j.interp || !pending.contains(j.key)) continue;
                any = true;
                if (std::ranges::any_of(programs_of(j), [&](u64 key) { return key && compiling.contains(key); })) continue;
                from = k, at = n;
                return pick::TAKE;
            }
        return any ? pick::WAIT : pick::NONE;
    }
