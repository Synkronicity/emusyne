    bool shared_cache{}; // every thread's caches[] is the one
    // How many warm jobs' pipelines go into that one cache; those past it are left to the driver's own, as where each thread
    // has a cache to itself. AMD's Windows driver keeps some 29 KB for a pipeline there (47 MB for 1,648, 568 MB for the 21,000
    // of a first start of Rise of the Tomb Raider with its disc's programs), all of it read at every start and written at the
    // end: Mirror's Edge's disc holds 22,187 programs, 43,641 such pipelines.
    static constexpr u32 WARM_CACHED_MOST = 16384;
    std::atomic<u32> warm_cached{};
    std::unordered_set<u64> pending, building;
    // What a draw stands still for this moment (linked_waited): looked for by every thread as it takes its next job, whichever lane it
    // is in and whatever is in front of it there.
    std::vector<u64> wanted;
    bool take_wanted(size_t &from, size_t &at) const {
        for (const u64 key : wanted)
            if (pending.count(key))
                for (from = 0; from < queues.size(); ++from)
                    for (at = 0; at < queues[from].size(); ++at)
                        if (queues[from][at].key == key) return true;
        return false;
    }
    std::unordered_map<u64, VkPipeline> built;
    // The halves built, kept for every pipeline that holds them (null: being built, queued, or failed).
    std::unordered_map<u64, VkPipeline> halves;
    std::atomic<u64> builds{}; // whole ones built, a count read without the lock
    size_t halves_opening{};   // of those queued as the pack opened, not built yet
    size_t whole_opening{};    // the same of the whole pipelines, with fast_linking
    size_t general_opening{};  // and of the halves of general variants (stands_in)
    size_t exports_opening{};  // and of the memory exports' (EXPORT): waited for in either order, nothing stands in for one
    // And of the halves of programs found while a frontend held the machine (the disc's, with open states: build_open_ahead,
    // build_forms_ahead): built behind the progress bar, as the whole pipelines' are (warm_ahead). And those built so.
    size_t found_opening{};
    u64 found_built{};
    u64 halves_built{}, halves_failed{}, half_ns{};
    u64 exports_built{}, export_ns{}; // the memory exports' (EXPORT)
    std::unordered_map<u64, VkShaderModule> modules; // the threads'
    std::vector<std::thread> threads;
    std::vector<VkPipelineCache> caches; // the threads' (the worker's where they share it)
    // The one a thread builds into. The interpreter's queue has a thread past the lanes', which takes the other lanes' jobs where they
    // share their cache: into that one as well, or what it built was in no file and built again at the next start.
    VkPipelineCache cache_for(size_t which) const {
        return which < caches.size() ? caches[which] : shared_cache && !caches.empty() ? caches.front() : VK_NULL_HANDLE;
    }
    bool stopping{};
    // The driver caches' saved parts, each read by a thread of its own as the pack opens. MoltenVK compiles every shader of
    // a part as it makes the cache (2026-12-16: over a minute, for a game whose shaders macOS had not compiled for this app),
    // and the window's thread had made them all, one after another, showing nothing. The compile threads begin once all are
    // in. `skipped`: one was not read (closed first), so the file is not written over.
    std::vector<std::thread> loaders;
    u32 parts_left{};
    u64 part_bytes{}, part_bytes_done{};
    bool skipped{};
    size_t opened_with{}; // jobs queued as the pack opened
    bool hurry{};         // the machine waits for them: on the faster cores
    // What the threads did: pipelines built, failed; when they began, the last finished.
    u64 thread_builds{}, thread_failures{}, thread_ns{};
    clock_type::time_point began{}, finished{};
    bool report{};
