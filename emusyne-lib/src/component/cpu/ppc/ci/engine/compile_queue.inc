void engine::check_code() {
    const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now - code_checked_at < 1000 || !m.ram) return;
    const std::lock_guard held(lock);
    code_checked_at = now, ++code_looks;
    const u8 *ram = m.ram(m.opaque);
    for (auto &[key, b] : blocks) {
        if (!b->native) continue;
        code_words += b->made_of.size();
        bool planned = false;
        for (const auto &[at, word] : b->made_of) {
            const u32 holds = u32{ram[at]} << 24 | u32{ram[at + 1]} << 16 | u32{ram[at + 2]} << 8 | ram[at + 3];
            if (holds == word) continue;
            // A word of the trace as planned, past the instruction the compile ended before: none of its code is of it.
            if (std::ranges::none_of(b->native->segments, [&](const auto &g) { return at - g.physical < 4 * g.n; })) {
                planned = true;
                continue;
            }
            if (b->differed + 1 == code_looks && ++code_old <= 60)
                std::fprintf(stderr, "[ppc-ci] OLD CODE: the native block at %016llx (physical %08x) (%s, %zu segments) was made of %08x at %08x, where RAM holds %08x for two looks now\n",
                             static_cast<unsigned long long>(b->ea), b->physical, b->native->first ? "its first code" : "a trace", b->native->segments.size(), word, at, holds);
            b->differed = code_looks;
            planned = false;
            break;
        }
        code_planned += planned;
    }
}

// A hot block's compile queued: its inputs copied, so the job shares no lifetime with the block.
void engine::enqueue(core &c, block *b, u64 store_key, jit::region::found around, bool region, u64 enter) {
    note_traced(b->physical >> 12);
    const u64 asked = jobs_told() ? steady_ns() : 0;
    compile_job job{b->serial, store_key, b->ea, b->physical, b->sf, free_layouts(), b->jit_words, b->jit_io};
    if (traces) {
        const u64 looked = steady_ns();
        job.t = build_trace(c, *b);
        const u64 traced = steady_ns();
        stats.trace_look_ns += traced - looked;
        job.traced = !job.t.segments.empty();
        if (regions_on() && region && job.traced) {
            if (!around.runs.empty())
                for (const auto &place : around.places)
                    if (place.entry && place.ea != around.start && place.ea == enter) job.enter = enter;
            job.region = around.runs.empty() ? look_region(c, *b) : std::move(around);
            if (job.t.loops && !job.region.back) job.region = {};
            const u64 took = steady_ns() - traced;
            ++stats.region_looks, stats.region_look_ns += took, stats.region_look_most = std::max(stats.region_look_most, took);
        }
    }
    if (b->keyed && !job.traced) { // (only a trace says it is keyed)
        job.t.keyed = job.traced = true;
        job.t.segments.push_back({b->ea, b->physical, b->jit_words, b->jit_io});
    }
    if (traces) {
        const auto reads = [&](u32 page) {
            if (page != (b->physical >> 12) && std::ranges::find(job.pages, page, &std::pair<u32, u64>::first) == job.pages.end()) job.pages.push_back({page, page_generation[page]});
        };
        for (const auto &seg : job.t.segments) reads(seg.physical >> 12);
        // (Each run of a region's code, its callees' too, with the words it is one of.)
        const auto runs_of = [&](auto &&with) {
            for (const auto &run : job.region.runs) with(run, job.region.words);
            for (const auto &callee : job.region.callees)
                for (const auto &run : callee.runs) with(run, callee.words);
        };
        runs_of([&](const auto &run, const auto &) { reads(run.physical >> 12); });
        job.t.mappings_followed = job.traced && m.follows_mappings && m.follows_mappings(m.opaque, c, b->sf);
        // The pages it runs on into and those it leaves to by a constant address: the first as copied, the second to link to.
        std::vector<std::pair<u64, u32>> leads;
        if (job.t.mappings_followed) {
            std::vector<u64> exits = static_exits(job.t, b->sf);
            if (const auto &last = job.t.segments.back(); !job.t.loops) exits.push_back(zext32(last.ea + 4 * last.words.size())); // (ended by its length)
            if (job.t.return_to != ~0ull) exits.push_back(job.t.return_to);
            for (const u64 ea : exits)
                if (u32 physical{}; ea >> 12 != b->ea >> 12 && m.code_page(m.opaque, c, ea, physical)) job.t.far_exits.push_back({ea, physical});
            // (A region's: where each run of its code goes on, and its branch goes.)
            runs_of([&](const auto &run, const auto &words) {
                const u64 last = run.ea + 4ull * (run.count - 1);
                const auto end = jit::region::detail::ends(words[run.first + run.count - 1], last);
                for (const u64 ea : {last + 4, end.taken})
                    if (u32 physical{}; !(ea >> 32) && ea >> 12 != b->ea >> 12 && m.code_page(m.opaque, c, ea, physical)) job.region_exits.push_back({ea, physical});
            });
            for (const auto &seg : job.t.segments) leads.push_back({seg.ea, seg.physical});
            runs_of([&](const auto &run, const auto &) { leads.push_back({run.ea, run.physical}); });
            leads.insert(leads.end(), job.region_exits.begin(), job.region_exits.end());
            leads.insert(leads.end(), job.t.far_exits.begin(), job.t.far_exits.end());
        }
        // (Its own page's mapping is that it was entered by; not where a region may have a way in on another page: any place there, as
        // region::build makes one behind a call whose callee it has no room for.)
        bool elsewhere = false;
        for (const auto &place : job.region.places) elsewhere |= place.ea >> 12 != b->ea >> 12;
        if (job.t.mappings_followed)
            for (const auto &[ea, physical] : leads) {
                const u32 page = static_cast<u32>(ea) >> 12, holds = (physical >> 12) + 1;
                if (page == static_cast<u32>(b->ea) >> 12 && !elsewhere) continue;
                // (Built from another page there before: no change told of it. Those go now.)
                if (const u32 was = mapping_of(page); was && was != holds) ++stats.mappings_missed, mapping_gone(page, 1);
                run_into_count += !run_into[page].exchange(holds, std::memory_order_seq_cst);
                if (std::find(job.mappings.begin(), job.mappings.end(), std::pair{page, holds}) == job.mappings.end()) job.mappings.push_back({page, holds});
            }
        // Read again now that a change is told of: one since the trace was built is seen here (the machine writes the TLB, then
        // reads mapping_of, with a full barrier between).
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (const auto &[ea, physical] : leads) {
            if (!job.t.mappings_followed) break;
            u32 now{};
            job.t.mappings_followed = m.code_page(m.opaque, c, ea, now) && now == physical;
        }
        if (!job.t.mappings_followed) job.mappings.clear(), job.t.far_exits.clear(), job.region_exits.clear();
    }
    {
        // Its instructions covered while it waits (the engine's lock is held: the hot exit's).
        std::vector<u32> &mine = pending_cover_of[store_key];
        const auto cover = [&](u32 physical, size_t count) {
            for (size_t i = 0; i < count; ++i)
                if (pending_cover.try_emplace(physical + 4 * static_cast<u32>(i), store_key).second) mine.push_back(physical + 4 * static_cast<u32>(i));
        };
        if (job.traced)
            for (const auto &seg : job.t.segments) cover(seg.physical, seg.words.size());
        else cover(b->physical, b->jit_words.size());
        // (A region's: where its blocks begin.)
        for (size_t r = 0, k = 0; k < job.region.places.size() && r < job.region.runs.size();) {
            const auto &run = job.region.runs[r];
            const u64 ea = job.region.places[k].ea;
            if (ea >= run.ea + 4ull * run.count) ++r;
            else if (++k; ea >= run.ea) cover(run.physical + static_cast<u32>(ea - run.ea), 1);
        }
    }
    if (code_check()) {
        const auto of = [&](u32 physical, const std::vector<u32> &words) {
            for (size_t i = 0; i < words.size(); ++i) job.made_of.push_back({physical + 4 * static_cast<u32>(i), words[i]});
        };
        if (job.traced)
            for (const auto &seg : job.t.segments) of(seg.physical, seg.words);
        else of(b->physical, b->jit_words);
        for (const auto &tail : job.t.tails) of(tail.physical, tail.words);
    }
    {
        const std::lock_guard held(jobs_lock);
        if (asked) {
            job.row = static_cast<u32>(job_rows.size()), job_row_of[store_key] = job.row;
            job_row row{b->ea, asked, steady_ns() - asked};
            for (const auto &seg : job.t.segments) row.instructions += static_cast<u32>(seg.words.size());
            row.before = static_cast<u32>(jobs.size());
            job_rows.push_back(row);
        }
        jobs.push_back(std::move(job));
    }
    const u64 now_queued = queued.fetch_add(1, std::memory_order_release) + 1;
    stats.most_queued = std::max(stats.most_queued, now_queued);
    ++stats.native_queued;
}

bool engine::work_one() {
    compile_job job;
    {
        const std::lock_guard held(jobs_lock);
        if (jobs.empty()) return false;
        // Newest first: what got hot last is what runs now (a boot's thousands of jobs, mostly code that has run its
        // course, ahead of it cost seconds); XBOX360_JIT_FIFO=1: oldest first, as before.
        static const bool fifo = test_env("XBOX360_JIT_FIFO") != nullptr;
        if (fifo) {
            job = std::move(jobs.front());
            jobs.erase(jobs.begin());
        } else {
            job = std::move(jobs.back());
            jobs.pop_back();
        }
    }
    queued.fetch_sub(1, std::memory_order_acq_rel);
    const u64 begun = job.row != ~0u ? steady_ns() : 0;
    u32 ended_at = 0;
    std::unique_ptr<jit::native_block> nb;
    u32 region_blocks = 0, region_instructions = 0, left_out = 0;
    {
        const compile_timer timed{compile_ns};
        // XBOX360_JIT_SLOW_MS=n (a test switch): each compile that took that long, told.
        static const char *slow_env = test_env("XBOX360_JIT_SLOW_MS");
        const auto slow_from = slow_env ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (!job.region.runs.empty())
            if (jit::trace r = make_region(job.region, job.t, &left_out); !r.segments.empty()) {
                if (left_out) regions_cut.fetch_add(1, std::memory_order_relaxed), regions_left_out.fetch_add(left_out, std::memory_order_relaxed);
                if (job.enter != ~0ull && std::ranges::none_of(r.segments, [&](const auto &g) { return g.ea == job.enter; })) regions_past.fetch_add(1, std::memory_order_relaxed);
                r.mappings_followed = job.t.mappings_followed, r.far_exits = std::move(job.region_exits);
                nb = jit::compile_trace_x64(jit_layout, r, job.sf, &ended_at, job.free_layout);
                if (nb) {
                    region_blocks = static_cast<u32>(r.segments.size());
                    for (const auto &seg : r.segments) region_instructions += static_cast<u32>(seg.words.size());
                    if (code_check()) {
                        job.made_of.clear();
                        for (const auto &seg : r.segments)
                            for (size_t i = 0; i < seg.words.size(); ++i) job.made_of.push_back({seg.physical + 4 * static_cast<u32>(i), seg.words[i]});
                    }
                } else regions_refused.fetch_add(1, std::memory_order_relaxed);
            }
        if (!nb)
            nb = job.traced ? jit::compile_trace(jit_layout, job.t, job.sf, &ended_at, job.free_layout)
                            : jit::compile(jit_layout, job.words, job.io, job.ea, job.physical, job.sf, &ended_at, job.free_layout);
        if (slow_env) {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - slow_from).count();
            size_t words = job.words.size();
            for (const auto &seg : job.t.segments) words += seg.words.size();
            if (ms >= std::atof(slow_env))
                std::fprintf(stderr, "[ci-job] slow: %08llx (%s, %zu segments, %zu words in): %.1f ms, %s, %u instructions\n",
                             static_cast<unsigned long long>(job.ea), job.traced ? "a trace" : "a block", job.t.segments.size(), words, ms,
                             nb ? "native code" : "nothing", nb ? nb->n : 0u);
        }
        if (job_watched(job.ea)) {
            std::fprintf(stderr, "[ci-job] %08llx compiled (%s, %zu segments): %s, %u instructions, ends before %08x\n",
                         static_cast<unsigned long long>(job.ea), job.traced ? "a trace" : "the block's words", job.t.segments.size(),
                         nb ? "native code" : "nothing", nb ? nb->n : 0u, ended_at);
        }
    }
    {
        const std::lock_guard held(jobs_lock);
        done.push_back({job.serial, job.store_key, std::move(nb), ended_at, std::move(job.pages), std::move(job.mappings), std::move(job.made_of), job.row, region_blocks, region_instructions});
        if (begun) job_rows[job.row].begun = begun, job_rows[job.row].made = steady_ns();
    }
    any_done.store(true, std::memory_order_release);
    return true;
}

// The finished compiles attached to their blocks, where these are still the ones compiled. The
// entry counts are set just below HOT: each context's next CI entry of the block leaves the chain
// once more, and that thread (in that context) publishes the native code.
void engine::adopt() {
    std::vector<compile_done> ready;
    {
        const std::lock_guard held(jobs_lock);
        ready.swap(done);
        any_done.store(false, std::memory_order_relaxed);
    }
    const std::lock_guard held(lock);
    for (compile_done &d : ready) {
        if (auto covered = pending_cover_of.find(d.store_key); covered != pending_cover_of.end()) {
            for (const u32 at : covered->second)
                if (auto it = pending_cover.find(at); it != pending_cover.end() && it->second == d.store_key) pending_cover.erase(it);
            pending_cover_of.erase(covered);
        }
        auto found = blocks.find(d.store_key);
        bool pages_changed = false;
        for (const auto &[page, generation] : d.pages) pages_changed |= page_generation[page] != generation;
        for (const auto &[page, holds] : d.mappings) pages_changed |= mapping_of(page) != holds;
        // Built for the other layout (free running started or stopped since it was queued): dropped.
        const bool other_layout = d.nb && d.nb->free_layout != free_layouts();
        if (found == blocks.end() || found->second->serial != d.serial || (found->second->native && !found->second->native->first) || pages_changed || other_layout) {
            if (job_watched(d.store_key >> 32))
                std::fprintf(stderr, "[ci-job] %08llx dropped: block %s, serial %s, native already %d, pages changed %d, other layout %d\n",
                             static_cast<unsigned long long>(d.store_key >> 32), found == blocks.end() ? "gone" : "there",
                             found != blocks.end() && found->second->serial != d.serial ? "rebuilt" : "same",
                             found != blocks.end() && found->second->native != nullptr, pages_changed, other_layout);
            ++stats.native_stale;
            continue;
        }
        if (job_watched(d.store_key >> 32))
            std::fprintf(stderr, "[ci-job] %08llx adopted: %s\n", static_cast<unsigned long long>(d.store_key >> 32), d.nb ? "native code attached" : "nothing to attach");
        block *b = found->second.get();
        // A trace through other pages: dropped with its block when one of them changes.
        if (d.nb)
            for (const auto &[page, generation] : d.pages) trace_cover[page].insert(d.store_key);
        if (d.nb)
            for (const auto &[page, holds] : d.mappings)
                if (page != static_cast<u32>(b->ea) >> 12) runs_into[page].insert(d.store_key);
        const bool made = d.nb != nullptr;
        if (d.region_blocks) {
            ++stats.regions, stats.region_blocks += d.region_blocks, stats.region_instructions += d.region_instructions;
            // Its blocks' own first code counts from anew: what comes there now comes from outside of it.
            for (const auto &g : d.nb->segments) {
                if (g.n) region_places[g.physical] = d.store_key;
                if (const auto at = blocks.find((static_cast<u64>(static_cast<u32>(g.ea)) << 32) | g.physical); at != blocks.end() && at->second->native && at->second->native->first && !at->second->wanted)
                    at->second->runs = first_runs;
            }
        }
        auto ways_in = made ? std::move(d.nb->ways_in) : std::vector<std::unique_ptr<jit::native_block>>{};
        note_compiled(b, std::move(d.nb), d.ended_at);
        // Where a region's calls return: its way in there the block's code, in place of the first compile's. It goes with the
        // region, so with each of its pages.
        for (auto &way : ways_in) {
            const u64 key = (static_cast<u64>(static_cast<u32>(way->ea)) << 32) | way->physical;
            const auto at = blocks.find(key);
            if (at == blocks.end() || (at->second->native && !at->second->native->first)) continue;
            block *const x = at->second.get();
            trace_cover[b->physical >> 12].insert(key);
            for (const auto &[page, generation] : d.pages) trace_cover[page].insert(key);
            for (const auto &[page, holds] : d.mappings) runs_into[page].insert(key);
            x->native_tried = x->wanted = true, x->runs = std::numeric_limits<i32>::max();
            jit::set_cells(*way, x->cells.get());
            if (x->native) {
                for (const auto &[from, offset] : x->linked) jit::link(*from, offset, *way);
                x->linked = {};
                jit::lead_on(*x->native, *way, true);
                x->led = std::move(x->native);
            }
            x->native = std::move(way);
            link_native(x);
            if (x->cells) x->cells[0].p.entry.unused = HOT - 1; // (its next entry by the CI's cells publishes it)
            b->native->ways_at.push_back(key);
            ++stats.region_ways_in;
        }
        if (made) b->made_of = std::move(d.made_of), b->differed = 0; // (refused: its first code stays, of the words it was made of)
        if (d.row != ~0u && made) {
            const std::lock_guard rows(jobs_lock);
            job_rows[d.row].attached = steady_ns(), job_rows[d.row].entries = b->cells ? b->cells[0].p.entry.unused - HOT : 0;
        }
        if (b->native && b->cells) b->cells[0].p.entry.unused = HOT - 1;
    }
}

void engine::write_jobs() {
    const std::lock_guard rows(jobs_lock);
    if (FILE *f = std::fopen(test_env("XBOX360_JIT_JOBS"), "w")) {
        for (const job_row &j : job_rows)
            std::fprintf(f, "%llx %llu %llu %llu %llu %llu %llu %u %u %u\n", static_cast<unsigned long long>(j.ea), static_cast<unsigned long long>(j.asked), static_cast<unsigned long long>(j.read),
                         static_cast<unsigned long long>(j.begun), static_cast<unsigned long long>(j.made), static_cast<unsigned long long>(j.attached), static_cast<unsigned long long>(j.published),
                         j.instructions, j.entries, j.before);
        std::fclose(f);
        std::fprintf(stderr, "[ppc ci] %zu traces' ways told\n", job_rows.size());
    }
}
