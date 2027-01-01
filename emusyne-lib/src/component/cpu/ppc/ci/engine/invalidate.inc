void engine::note_gone(u32 physical_page, size_t dropped, gone why) {
    static constexpr const char *names[] = {"icbi", "RAM written", "traces through a dropped page", "device cells forgotten", "a block rebuilt for a device", "a mapping gone"};
    const auto w = static_cast<size_t>(why);
    ++stats.gone_pages[w], stats.gone_blocks[w] += dropped;
    const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now - bulk.from > 1000) {
        if (bulk.pages >= 256 && bulk.told <= 40) {
            std::fprintf(stderr, "[ppc-ci] within a second %u pages' code was dropped:", bulk.pages);
            for (size_t i = 0; i < bulk.by.size(); ++i)
                if (bulk.by[i]) std::fprintf(stderr, " %s %u;", names[i], bulk.by[i]);
            std::fprintf(stderr, "\n");
        }
        bulk.from = now, bulk.pages = 0, bulk.first = physical_page, bulk.by = {};
    }
    ++bulk.by[w];
    if (++bulk.pages == 256 && ++bulk.told <= 40)
        std::fprintf(stderr, "[ppc-ci] 256 pages' code dropped in %llu ms, from physical page %05x to %05x, the last by %s; this thread's last icbi at %08llx, called from %08llx\n",
                     static_cast<unsigned long long>(now - bulk.from), bulk.first, physical_page, names[w], static_cast<unsigned long long>(PPC::last_icbi_pc),
                     static_cast<unsigned long long>(PPC::last_icbi_lr));
}

void engine::invalidate_page(u32 physical_page, gone why, u32 word) {
    const std::lock_guard held(lock);
    // A page that goes only for its own blocks' traces (they run through one that changed, or into one no longer mapped) holds the
    // instructions it held: the traces through it from others are right as they are, and what is being compiled of it too. Dropping
    // those as well went on from page to page, through nearly all of a program at once where its traces are many (XBOX360_COVER_CHAIN=1:
    // so, a test's).
    static const bool chain = test_env("XBOX360_COVER_CHAIN") && test_env("XBOX360_COVER_CHAIN")[0] == '1';
    const bool changed = chain || (why != gone::COVER && why != gone::MAPPING);
    if (chain) word = ~0u;
    built_pages[(physical_page >> 6) & ((1u << 14) - 1)].fetch_and(~(1ull << (physical_page & 63)), std::memory_order_acq_rel);
    if (changed) ++page_generation[physical_page];
    // The page's mark for traces goes down only where none through it stays, and never for a moment else: holds_code asks without the
    // lock, and an icbi on another thread that found it down would leave what stays with the words it was for.
    const auto none_through = [&] { traced_pages[(physical_page >> 6) & ((1u << 14) - 1)].fetch_and(~(1ull << (physical_page & 63)), std::memory_order_acq_rel); };
    // Traces through this page from blocks on others: those blocks' pages go too (their aperture
    // slots with them), so that no native code runs this page's old instructions.
    if (auto cover = trace_cover.find(physical_page); changed && cover != trace_cover.end()) {
        std::vector<u32> pages;
        std::unordered_set<u64> stay;
        for (const u64 key : cover->second)
            if (auto it = blocks.find(key); it != blocks.end() && it->second->native && (it->second->physical >> 12) != physical_page) {
                const auto &segments = it->second->native->segments;
                if (word != ~0u && !segments.empty() && std::none_of(segments.begin(), segments.end(), [&](const auto &s) { return word - s.physical <= 4 * s.n; })) { // (and the one after its last)
                    stay.insert(key);
                    continue;
                }
                pages.push_back(it->second->physical >> 12);
            }
        // (Those that stay are found by the page's next change as ever, by their list and the page's mark.)
        if (stay.empty()) none_through(), trace_cover.erase(cover);
        else cover->second = std::move(stay);
        std::sort(pages.begin(), pages.end());
        pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
        stats.cover_pages += pages.size();
        for (const u32 page : pages) invalidate_page(page, gone::COVER);
    }
    else if (changed) none_through();
    // Links waiting for a block in this page: their sources are in it too (links stay in a page).
    pending_links.erase(physical_page);
    // Those from other pages: back to the dispatch, until there is native code here again.
    if (auto page = far_exits.find(physical_page); page != far_exits.end())
        for (const auto &[key, exits] : page->second)
            for (const far_exit &e : exits) jit::unlink(*e.from, e.offset), ++far_links_cut;
    // The page's aperture slots, here under the lock and not by the caller after it: who counts the dropped blocks to free them
    // (dropped, under the lock too) and notes which threads are inside then must find no way left into them. A thread that came
    // in by a slot not cleared yet, after that count, was not waited for: its block was freed while it ran there, and its next
    // guard was in no block's code (Far Cry 3's boot, 1 start in 100; with 2 ms between the two, the first).
    if (m.invalidate_code) m.invalidate_code(m.opaque, physical_page);
    auto found = by_page.find(physical_page);
    if (found == by_page.end()) return;
    note_gone(physical_page, found->second.size(), why);
    bool native_went = false;
    std::vector<u32> with; // the pages of the ways into regions that go here
    u32 marks = ~0u;
    for (block *b : found->second) {
        if (const u32 page = static_cast<u32>(b->ea) >> 12; changed && word == ~0u && page != marks) called.pages.erase(marks = page);
        if (b->native)
            for (const u64 key : b->native->ways_at)
                if (static_cast<u32>(key) >> 12 != physical_page) with.push_back(static_cast<u32>(key) >> 12);
        const u64 store_key =
            (static_cast<u64>(static_cast<u32>(b->ea)) << 32) | b->physical | (b->sf ? 1ull << 31 : 0);
        if (auto it = blocks.find(store_key); it != blocks.end()) {
            if (b->cells) by_cells.erase(reinterpret_cast<uintptr_t>(b->cells.get()));
            for (jit::native_block *const n : {b->native.get(), b->led.get()})
                if (n) by_code.erase(reinterpret_cast<uintptr_t>(n->code)), drop_far_exits(*n), native_went = true;
            graveyard.push_back(std::move(it->second));
            blocks.erase(it);
            ++stats.invalidated_blocks;
        }
    }
    by_page.erase(found);
    if (native_went) forget_returns();
    std::sort(with.begin(), with.end());
    with.erase(std::unique(with.begin(), with.end()), with.end());
    for (const u32 page : with) invalidate_page(page, gone::COVER);
}

void engine::forget_returns() {
    for (const auto &c : noting)
        if (core *const at = c.load(std::memory_order_acquire)) at->forget_notes();
}

// The MMU took away what `count` linear pages from `first` showed, or shows another page there: the traces that run on into
// them go, with their blocks' pages, as where the code there is written.
void engine::mapping_gone(u32 first, u32 count) {
    const std::lock_guard held(lock);
    std::vector<u32> pages;
    for (u32 page = first; page < first + count && page < LINEAR_CODE_PAGES; ++page) {
        if (!run_into[page].exchange(0, std::memory_order_acq_rel)) continue;
        --run_into_count;
        ++stats.mappings_gone;
        const auto traces_there = runs_into.find(page);
        if (traces_there == runs_into.end()) continue;
        for (const u64 key : traces_there->second)
            if (auto it = blocks.find(key); it != blocks.end() && it->second->native) pages.push_back(it->second->physical >> 12), ++stats.mapping_traces;
        runs_into.erase(traces_there);
    }
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    stats.mapping_pages += pages.size();
    for (const u32 page : pages) invalidate_page(page, gone::MAPPING);
}
void engine::mappings_gone() {
    if (!run_into_count.load(std::memory_order_acquire)) return; // (a whole TLB is cleared by 256 of these and more)
    const std::lock_guard held(lock);
    std::vector<u32> linear;
    for (u32 page = 0; page < LINEAR_CODE_PAGES; ++page)
        if (mapping_of(page)) linear.push_back(page);
    for (const u32 page : linear) mapping_gone(page, 1);
}

void engine::invalidate_all() {
    const std::lock_guard held(lock);
    for (u32 i = 0; i < (1u << 20) / 64; ++i) built_pages[i].store(0, std::memory_order_relaxed), traced_pages[i].store(0, std::memory_order_relaxed);
    pending_links.clear();
    for (const auto &[page, targets] : far_exits)
        for (const auto &[key, exits] : targets)
            for (const far_exit &e : exits) jit::unlink(*e.from, e.offset);
    far_exits.clear();
    for (auto &[key, b] : blocks) graveyard.push_back(std::move(b));
    blocks.clear();
    by_cells.clear();
    by_code.clear();
    by_page.clear();
    trace_cover.clear();
    runs_into.clear();
    region_places.clear();
    for (u32 page = 0; page < LINEAR_CODE_PAGES; ++page) run_into[page].store(0, std::memory_order_relaxed);
    run_into_count = 0;
    forget_returns();
    // Every thread selects its context again before it next runs.
    epoch.fetch_add(1, std::memory_order_acq_rel);
    tls.key = ~0ull;
    tls.aperture = nullptr;
}

void engine::collect() {
    const std::lock_guard held(lock);
    natives_gone.fetch_add(1, std::memory_order_acq_rel);
    forget_returns();
    graveyard.clear();
    collect_asked.store(0, std::memory_order_release); // (all of them gone: none left for the compile thread)
}

size_t engine::dropped() {
    const std::lock_guard held(lock);
    return graveyard.size();
}

void engine::collect_first(size_t n) {
    const std::lock_guard held(lock);
    natives_gone.fetch_add(1, std::memory_order_acq_rel);
    forget_returns();
    graveyard.erase(graveyard.begin(), graveyard.begin() + static_cast<std::ptrdiff_t>(std::min(n, graveyard.size())));
}

size_t engine::dropped_soon() {
    const std::unique_lock held(lock, std::try_to_lock);
    return held.owns_lock() ? graveyard.size() : 0;
}

void engine::collect_asked_now() {
    const std::lock_guard held(lock);
    if (const size_t n = collect_asked.load(std::memory_order_acquire)) {
        natives_gone.fetch_add(1, std::memory_order_acq_rel);
        forget_returns();
        graveyard.erase(graveyard.begin(), graveyard.begin() + static_cast<std::ptrdiff_t>(std::min(n, graveyard.size())));
    }
    collect_asked.store(0, std::memory_order_release);
}
