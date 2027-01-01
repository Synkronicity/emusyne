u64 engine::run(core &c, u64 budget) {
    // This thread's state for another engine (the last machine's) dropped: started from scratch.
    if (tls.for_engine != engine_serial) {
        tls = engine_thread_state{};
        tls.for_engine = engine_serial;
    }
    run_state &rs = context_run_state(engine_serial);
    rs = run_state{};
    rs.thread = &tls;
    rs.budget = static_cast<i64>(budget);
    if (auto &mine = noting[c.regs.pir & 7]; mine.load(std::memory_order_relaxed) != &c) mine.store(&c, std::memory_order_release);
    if (++tls.hot.unmerged >= 64) merge_hot();
    tls.left_at = 0; // (between runs is the machine's: turns, sleeps)
    ++tls.hot.runs;
    tls.hot.run_budget += budget;
    // A kick that came since the last run looked (between chunks: the thread's turn, a sleep) is
    // kept: this run ends at once, and the turn looks again. Cleared here, a timer's or an
    // interrupt's kick landing after the turn's look was lost, and free running's native code,
    // which charges nothing, then ran on with nothing armed.
    tls.forfeit = 0;
    tls.free = jit && free_layouts();
    disarm();
    // The cached interpreter's kicks too (no JIT: x86-64 hosts, XBOX360_NO_JIT): its cells charge the run state's budget,
    // which a kick takes, so the chain leaves at its next block. Without it a kick armed event pages it has none of, and
    // a running thread saw its interrupt only when its chain ended by itself.
    if (!g_jit_guards.kick_budget && (!jit || !test_env("XBOX360_JIT_KICK_PAGES"))) g_jit_guards.kick_budget = &engine::kick_budget;
    g_jit_guards.describe = &engine::describe;
    if (jit && !jit_layout.ready) {
        jit_layout = make_layout(c, rs, guards_attached, census, profile);
        jit_layout.spin_pause = std::min<u32>(spin_pause, 64);
        if (!jit_layout.ready) jit = false;
    }
    while (rs.budget > 0 && !c.stopped && !c.suspended) {
        // Free running, EE set by a chain's interpreter cell (rfid, mtmsr): the machine asked now,
        // as the interpreter asks after the instruction, not at the next chunk (whose end only a
        // timer or a kick makes now that native code charges nothing).
        if (free_running && c.ee_check) [[unlikely]] {
            c.ee_check = false;
            if (c.mem.external_check) c.mem.external_check(c.mem.ctx, c);
            if (c.stopped) break;
        }
        if (!shared) {
            natives_gone.fetch_add(1, std::memory_order_acq_rel);
            if (!graveyard.empty()) forget_returns();
            graveyard.clear();
        }
        if (any_done.load(std::memory_order_acquire)) adopt();
        if (code_check()) [[unlikely]] check_code();
        if (specs_stale.load(std::memory_order_acquire)) [[unlikely]] {
            const std::lock_guard held(lock);
            if (specs_stale.exchange(false, std::memory_order_acq_rel) && !spec_pages.empty()) forget_io_specs();
        }
        if (rebuild_page != ~0u) {
            const std::lock_guard held(lock);
            if (rebuild_page != ~0u) {
                invalidate_page(rebuild_page, gone::REBUILD);
                rebuild_page = ~0u;
                ++stats.io_rebuilds;
            }
        }
        const u64 pc = c.regs.pc;
        const u64 key = m.key(m.opaque, c);
        engine_thread_state &mine = tls;
        mine.self = this;
        if (mine.epoch != epoch.load(std::memory_order_acquire)) {
            mine.epoch = epoch.load(std::memory_order_acquire);
            mine.key = ~0ull;
        }
        if (key != mine.key) {
            mine.aperture = m.select(m.opaque, key);
            mine.window = mine.aperture && m.window ? m.window(m.opaque) : nullptr;
            if (!mine.window) mine.aperture = nullptr;
            mine.key = key;
            ++tls.hot.contexts;
            ++tls.hot.switches_by_thread[c.regs.pir & 7];
        }
        notes_with_contexts(c, jit_layout.contexts_moved);
        // The window as the layer has it now: it can move between its views after the selection.
        if (mine.aperture && m.window) mine.window = m.window(m.opaque);
        u8 *const aperture = mine.window ? mine.aperture : nullptr, *const window = mine.window;
        // A PC above 4 GB: a key folded (its low word dispatched, the PC kept), else the interpreter's.
        // Asked only in real mode, where it matters (machine::fold_keys).
        // Data: the gate at every entry, whatever the mode now, as a chain entered in translated
        // mode reaches real mode inside it (the kernel's call into the hypervisor, a TLB miss's
        // interrupt) and folds() checks real mode at each access; asked only in real mode (to
        // 2026-12-12), the hypervisor's keyed data so reached never folded (Mirror's Edge's page
        // zeroing, 0x3D0). PCs: only where the chain is entered in real mode, as before.
        rs.fold = m.fold_keys && m.fold_keys(m.opaque, c);
        rs.fold_pc = rs.fold && (~c.regs.msr & (MSR_IR | MSR_DR));
        const bool folded = (pc >> 32) && folds(pc, c.regs.msr, MSR_IR, &rs);
        if (!aperture || ((pc >> 32) && !folded) || (pc & 3)) {
            if (!step(c, rs)) break;
            continue;
        }
        tls.hot.folded_entries += folded;
        rs.aperture = aperture;
        rs.window = window;
        rs.ram = m.ram(m.opaque);
        rs.m = &m;
        rs.exit = exit_kind::none;
        rs.left_op = 0;
        mine.active = &rs;
        // A kick while the loop was outside a chain: the run ends here.
        if (jit::word_kicks && jit::leave_asked(c)) mine.kicked = true;
        if (mine.kicked && !mine.forfeit) {
            mine.kicked = false;
            disarm();
            ++tls.hot.event_exits;
            break;
        }
        // Rule 4's test (XBOX360_JIT_UNMAP_EVERY=n): every nth chain the windows' mappings dropped,
        // so native accesses fault everywhere (with XBOX360_JIT_FAULT_SLOW_EVERY, some take the
        // slow path).
        static const u64 unmap_every = test_env("XBOX360_JIT_UNMAP_EVERY") ? std::strtoull(test_env("XBOX360_JIT_UNMAP_EVERY"), nullptr, 10) : 0;
        static u64 chain_count = 0;
        if (unmap_every && ++chain_count % unmap_every == 0) {
            PPC::host_mmu::invalidate_all();
            mine.key = ~0ull;
            continue;
        }
        void *const *p = *reinterpret_cast<void *const *const *>(aperture + (static_cast<u64>(static_cast<u32>(pc)) << 1));
        const i64 before = rs.budget;
        if (profile) c.profile_pc = static_cast<u32>(pc);
        // A window fault the CI cannot finish there comes back here, rs set for an exit.
        mine.entered_code = p[-1];
        mine.entered_pc = pc;
        if (exit_census && mine.left_at) tls.hot.between_ticks += host_ticks() - mine.left_at;
        enter(c, rs, reinterpret_cast<handler>(p[-1]), reinterpret_cast<const cell *>(p[-2]));
        if (exit_census) mine.left_at = host_ticks();
        ++tls.hot.chains_ended[static_cast<u8>(rs.exit) & 15];
        if (exit_census) {
            if (rs.exit == exit_kind::mode || rs.exit == exit_kind::ee) note_mode_exit(rs.left_op);
            // Where the others happened, by kind: the PC each left at.
            note_place(rs.exit, c.regs.pc, pc);
        }
        if (jit::word_kicks && jit::leave_asked(c)) mine.kicked = true;
        if (mine.kicked) {
            // A kick took the budget: what it took back, and out (the chain left at its next charge,
            // or at whatever exit it was making, which the next run takes up from the pc).
            rs.budget += mine.forfeit;
            mine.forfeit = 0;
            mine.kicked = false;
            if (mine.armed) {
                const u64 out = host_ticks();
                disarm();
                ++tls.hot.armed_kicks;
                tls.hot.disarm_ticks += host_ticks() - out;
            }
            const u64 ran = static_cast<u64>(before - rs.budget);
            c.cycles += ran;
            tls.hot.chain_instructions += ran;
            ++tls.hot.event_exits;
            // The chain was leaving hot when the kick came: taken up again (the next run enters the block past HOT).
            if (rs.exit == exit_kind::hot) rearm_hot(c);
            break;
        }
        const u64 ran = static_cast<u64>(before - rs.budget);
        c.cycles += ran;
        tls.hot.chain_instructions += ran;
        if (tell_chains) std::fprintf(stderr, "[ci chain] t%u: ran %llu, exit %u at %llx lr %llx, %lld left, %llu interrupts\n", static_cast<unsigned>(c.regs.pir), static_cast<unsigned long long>(ran), static_cast<unsigned>(rs.exit),
                                      static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.lr), static_cast<long long>(rs.budget), static_cast<unsigned long long>(c.interrupts_taken));
        switch (rs.exit) {
            case exit_kind::miss: {
                ++tls.hot.misses;
                // A chain that spent the slice to exactly 0 and then dispatched to a miss: the slice
                // ends here, as the interpreter's does (no instruction past it: a page that does not
                // translate would have its fetch's ISI taken a slice early). The next slice misses
                // again and builds.
                if (rs.budget <= 0) break;
                const u64 at = c.regs.pc;
                u32 physical{};
                const bool sf = c.mode64();
                if (!m.code_page(m.opaque, c, at, physical)) {
                    ++tls.hot.misses_stepped;
                    if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                    break;
                }
                const u64 store_key = (static_cast<u64>(static_cast<u32>(at)) << 32) | physical | (sf ? 1ull << 31 : 0);
                block *b = nullptr;
                bool published = false;
                {
                    const std::lock_guard held(lock);
                    if (auto found = blocks.find(store_key); found != blocks.end()) b = found->second.get(), ++stats.misses_found;
                    else b = build_best(c, at, physical, sf), ++stats.misses_built;
                    published = b && m.publish(m.opaque, static_cast<u32>(at), physical, best_p(b));
                    if (!published) ++stats.misses_unpublished;
                }
                if (b && !published && !b->cells) {
                    // (Native from its first run: the CI's in its place, to be entered by hand.)
                    const std::lock_guard held(lock);
                    invalidate_page(physical >> 12, gone::REBUILD);
                    b = build(c, at, physical, sf);
                }
                if (!published) {
                    // Not publishable: run it once from here.
                    if (!b) {
                        if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                        break;
                    }
                    rs.exit = exit_kind::none;
                    const i64 b0 = rs.budget;
                    enter(c, rs, b->rec.entry, b->rec.cells);
                    const u64 r = static_cast<u64>(b0 - rs.budget);
                    c.cycles += r;
                    tls.hot.chain_instructions += r;
                    if (rs.exit == exit_kind::budget) {
                        ++tls.hot.budget_exits;
                        finish_slice(c, rs);
                    } else if ((rs.exit == exit_kind::interp || rs.exit == exit_kind::pc64) && rs.budget > 0) {
                        if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                    } else if (rs.exit == exit_kind::hot) {
                        rearm_hot(c);
                    }
                }
                break;
            }
            case exit_kind::budget: {
                ++tls.hot.budget_exits;
                finish_slice(c, rs);
                break;
            }
            // The instruction the chain stopped at runs in the interpreter, if the slice has room
            // (else the next slice starts with it).
            case exit_kind::interp:
                ++tls.hot.interp_exits;
                ++tls.hot.exits_by_thread[c.regs.pir & 7];
                if (exit_census) note_exit(c.regs.pc, census_word(c, c.regs.pc));
                if (ci_watched(c.regs.pc)) {
                    // Watched: the block at the exit, and what the aperture holds for it now.
                    u32 physical{};
                    const bool page = m.code_page(m.opaque, c, c.regs.pc, physical);
                    const u64 key = (static_cast<u64>(static_cast<u32>(c.regs.pc)) << 32) | physical | (c.mode64() ? 1ull << 31 : 0);
                    const std::lock_guard held(lock);
                    const auto found = page ? blocks.find(key) : blocks.end();
                    block *b = found != blocks.end() ? found->second.get() : nullptr;
                    void *const *slot = rs.aperture ? *reinterpret_cast<void *const *const *>(rs.aperture + (static_cast<u64>(static_cast<u32>(c.regs.pc)) << 1)) : nullptr;
                    {
                        const auto nf = by_code.find(reinterpret_cast<uintptr_t>(mine.entered_code));
                        std::fprintf(stderr, "[ci-watch]   the chain was entered at %08llx: %s", static_cast<unsigned long long>(mine.entered_pc),
                                     nf != by_code.end() ? "native code" : "the CI's cells");
                        if (nf != by_code.end()) std::fprintf(stderr, " (%u instructions, %zu segments, %zu sites)", nf->second->n, nf->second->segments.size(), nf->second->sites.size());
                        std::fprintf(stderr, "\n");
                    }
                    std::fprintf(stderr, "[ci-watch] interp exit %08llx: msr %llx fpscr %x; block %s, native %d, tried %d, count %u; aperture %s\n",
                                 static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.msr), c.regs.fpscr,
                                 b ? "built" : "none", b && b->native, b && b->native_tried, b && b->cells ? b->cells[0].p.entry.unused : 0u,
                                 !b ? "-" : b->native && slot == b->native->P() ? "native" : slot == b->P() ? "the CI's" : "other");
                    // The blocks that end at it (their cells, then an interpreter cell here).
                    if (page) {
                        if (auto bp = by_page.find(physical >> 12); bp != by_page.end())
                            for (block *x : bp->second)
                                if (x != b && x->physical + 4 * x->n == physical) {
                                    void *const *xs = rs.aperture ? *reinterpret_cast<void *const *const *>(rs.aperture + (static_cast<u64>(static_cast<u32>(x->ea)) << 1)) : nullptr;
                                    const auto cov = pending_cover.find(x->physical);
                                    std::fprintf(stderr, "[ci-watch]   ending here: block %08llx (%u instructions), native %d, tried %d, count %u, covered %s; aperture %s\n",
                                                 static_cast<unsigned long long>(x->ea), x->n, x->native != nullptr, x->native_tried, x->cells ? x->cells[0].p.entry.unused : 0u,
                                                 cov != pending_cover.end() ? "yes" : "no",
                                                 x->native && xs == x->native->P() ? "native" : xs == x->P() ? "the CI's" : "other");
                                }
                    }
                    // The instruction before's block too (a loop's head just before a watched exit).
                    const u64 prev = c.regs.pc - 4;
                    u32 pphys{};
                    if (m.code_page(m.opaque, c, prev, pphys)) {
                        const u64 pkey = (static_cast<u64>(static_cast<u32>(prev)) << 32) | pphys | (c.mode64() ? 1ull << 31 : 0);
                        const auto pf = blocks.find(pkey);
                        block *pb = pf != blocks.end() ? pf->second.get() : nullptr;
                        void *const *pslot = rs.aperture ? *reinterpret_cast<void *const *const *>(rs.aperture + (static_cast<u64>(static_cast<u32>(prev)) << 1)) : nullptr;
                        std::fprintf(stderr, "[ci-watch]   before it %08llx: block %s, native %d, tried %d, count %u, native ends after %u of %u; aperture %s\n",
                                     static_cast<unsigned long long>(prev), pb ? "built" : "none", pb && pb->native, pb && pb->native_tried,
                                     pb && pb->cells ? pb->cells[0].p.entry.unused : 0u, pb && pb->native ? pb->native->n : 0u, pb ? static_cast<u32>(pb->jit_words.size()) : 0u,
                                     !pb ? "-" : pb->native && pslot == pb->native->P() ? "native" : pslot == pb->P() ? "the CI's" : "other");
                    }
                }
                if (rs.budget > 0 && !step(c, rs)) return budget - static_cast<u64>(rs.budget);
                break;
            case exit_kind::pc64:
                ++tls.hot.pc64_exits;
                if (rs.budget > 0 && !step(c, rs)) return budget - static_cast<u64>(rs.budget);
                break;
            case exit_kind::hot: {
                // A block's entries reached HOT: queue it, or publish its native code here.
                const u64 at = c.regs.pc;
                u32 physical{};
                if (!m.code_page(m.opaque, c, at, physical)) {
                    if (ci_watched(at)) std::fprintf(stderr, "[ci-watch] hot %08llx: no code page\n", static_cast<unsigned long long>(at));
                    break;
                }
                const bool sf = c.mode64();
                const u64 store_key = (static_cast<u64>(static_cast<u32>(at)) << 32) | physical | (sf ? 1ull << 31 : 0);
                bool queued_here = false;
                {
                    const std::lock_guard held(lock);
                    auto found = blocks.find(store_key);
                    if (found == blocks.end()) {
                        if (ci_watched(at))
                            std::fprintf(stderr, "[ci-watch] hot %08llx: no block under key %016llx (physical %08x, sf %d)\n",
                                         static_cast<unsigned long long>(at), static_cast<unsigned long long>(store_key), physical, sf);
                        break;
                    }
                    block *b = found->second.get();
                    if (ci_watched(at))
                        std::fprintf(stderr, "[ci-watch] hot %08llx: native %d, tried %d, charged %d, %zu JIT words\n",
                                     static_cast<unsigned long long>(at), b->native != nullptr, b->native_tried, charged(b->ea), b->jit_words.size());
                    if (b->native && !b->native->first) {
                        m.publish(m.opaque, static_cast<u32>(at), physical, b->native->P());
                        ++stats.native_published;
                        if (jobs_told()) {
                            const std::lock_guard rows(jobs_lock);
                            if (auto j = job_row_of.find(store_key); j != job_row_of.end() && !job_rows[j->second].published) job_rows[j->second].published = steady_ns();
                        }
                        if (b->led) jit::lead_on(*b->led, *b->native, false);
                        // Another context may still hold the CI's P: its next entry leaves once too.
                        if (b->cells) b->cells[0].p.entry.unused = HOT - 1;
                    } else if (b->native ? !b->wanted : !b->native_tried) {
                        static const bool fragments = test_env("XBOX360_JIT_FRAGMENTS") != nullptr;
                        if (auto covered = pending_cover.find(physical); !fragments && covered != pending_cover.end() && covered->second != store_key) {
                            // Inside a queued trace: hot again later, once that is in (it will not be entered then, mostly).
                            if (b->cells) b->cells[0].p.entry.unused = 0;
                            b->runs = first_runs;
                            ++stats.covered_waits;
                            static std::atomic<int> told{0};
                            if (test_env("XBOX360_CI_WATCH") && (at & 0xffffffffull) == (std::strtoull(test_env("XBOX360_CI_WATCH"), nullptr, 16) & 0xffffffffull) &&
                                told.fetch_add(1) < 400) {
                                size_t position = ~size_t{0}, length = 0;
                                {
                                    const std::lock_guard q(jobs_lock);
                                    length = jobs.size();
                                    for (size_t i = 0; i < jobs.size(); ++i)
                                        if (jobs[i].store_key == covered->second) { position = i; break; }
                                }
                                std::fprintf(stderr, "[ci-watch] %08llx waits for the trace from %08llx: %s (queue %zu long)\n",
                                             static_cast<unsigned long long>(at), static_cast<unsigned long long>(covered->second >> 32),
                                             position == ~size_t{0} ? "being compiled or done, not adopted" : ("queued at " + std::to_string(position)).c_str(), length);
                            }
                        } else {
                            // Past its function's start: the region is made from there, once, with a way in here. Where a
                            // region has the place already, its trace leads into that. (One too far on in a long function for the
                            // region from its start gets hot once more, and one of its own.)
                            block *whole = nullptr;
                            u64 whole_key = 0;
                            jit::region::found around;
                            const bool region = !regions_on() || !in_region(physical);
                            if (!region) ++stats.region_had;
                            else if (regions_on() && (!b->native || b->native->first) && !b->keyed && !sf && !charged(b->ea))
                                if (const u64 start = function_start(c, b->ea); start != b->ea) {
                                    if (u32 there{}; m.code_page(m.opaque, c, start, there)) {
                                        whole_key = (static_cast<u64>(static_cast<u32>(start)) << 32) | there;
                                        if (const auto f = blocks.find(whole_key); f != blocks.end()) {
                                            block *const x = f->second.get();
                                            if ((x->native ? x->native->first : !x->native_tried) && !x->wanted && !charged(x->ea))
                                                if (around = look_region(c, *x, b->ea); !around.runs.empty()) whole = x;
                                        }
                                    }
                                }
                            if (whole) {
                                whole->native_tried = whole->wanted = true, whole->runs = std::numeric_limits<i32>::max();
                                b->runs = first_runs;
                                if (b->cells) b->cells[0].p.entry.unused = 0;
                                ++stats.region_from_start;
                                enqueue(c, whole, whole_key, std::move(around), true, b->ea), queued_here = true;
                            } else {
                                b->native_tried = b->wanted = true, b->runs = std::numeric_limits<i32>::max();
                                if (!charged(b->ea)) enqueue(c, b, store_key, {}, region), queued_here = true;
                            }
                        }
                    } else b->runs = std::numeric_limits<i32>::max(); // (its trace refused, or not made yet: on as it is)
                }
                // (With the engine's lock let go: a wake takes the host some 13 us, and the other threads wait for the lock.)
                if (queued_here && wake_worker) wake_worker(wake_opaque);
                // XBOX360_JIT_SYNC=hot: compiled here and now, then adopted as a worker's would be (its
                // entry count just below HOT): the block's next entry publishes it.
                if (queued_here && jit_sync_hot) {
                    while (work_one()) {
                    }
                    adopt();
                }
                break;
            }
            case exit_kind::mode:
                // Native mtfsf changed FPSCR[RN] or [NI]: the next chain is entered in the context
                // the new modes want (engine::enter); nothing else to do.
                break;
            case exit_kind::ee:
                // Native mtmsrd set EE: the machine asked for a pending interrupt, as core::run asks.
                if (c.mem.external_check) c.mem.external_check(c.mem.ctx, c);
                break;
            case exit_kind::yield:
                // Native code at a spin hint, its sibling on this host thread waiting (core::spin_yield): the chunk
                // ends after it, for the sibling's turn.
                ++tls.hot.yield_exits;
                return budget - static_cast<u64>(rs.budget > 0 ? rs.budget : 0);
            case exit_kind::event:
                // A kick armed this thread's event pages (free running: an interrupt for it): the
                // chunk ends at this block's entry, nothing of it run, for the thread to take it.
                ++tls.hot.event_exits;
                if (mine.armed) disarm();
                else if (g_jit_guards.unprotect) // the host's own arming (no kick_budget)
                    for (unsigned i = 0; i < g_jit_guards.event_count; ++i) g_jit_guards.unprotect(g_jit_guards.event_first + i);
                return budget - static_cast<u64>(rs.budget > 0 ? rs.budget : 0);
            case exit_kind::guard: {
                // A guard stopped a native block at its entry: it runs once as the CI's, whose
                // interpreter cells raise what the guard stood for (FP unavailable) or follow the
                // FPSCR's modes.
                ++tls.hot.guard_exits;
                // A unit's guard inside a block (on_guard restored the registers at the instruction that needs the unit): its
                // unavailable interrupt there, as h_unit_off raises it; where the unit is on but not in the fast path's mode
                // (FPSCR[NI] or [RN], VSCR[NJ]), that instruction the interpreter's.
                if (const u8 u = std::exchange(t_unit_fired, u8{0})) {
                    const bool fp = u == 1;
                    if (!(c.regs.msr & (fp ? MSR_FP : MSR_VEC))) {
                        ++tls.hot.unit_traps;
                        const u64 here = c.regs.pc;
                        c.cia = here;
                        c.regs.pc = c.next_address(here + 4);
                        c.interrupt(fp ? VEC_FP_UNAVAILABLE : VEC_VMX_UNAVAILABLE, here, 0);
                        --rs.budget;
                    } else if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                    break;
                }
                if (!(c.regs.msr & MSR_FP)) ++tls.hot.guard_why[0];
                if (c.regs.fpscr & 3) ++tls.hot.guard_why[1];
                if (c.regs.fpscr & 4) ++tls.hot.guard_why[2];
                if (!(c.regs.msr & MSR_VEC)) ++tls.hot.guard_why[3];
                if (!(c.regs.vscr & (1u << 16))) ++tls.hot.guard_why[4];
                const u64 at = c.regs.pc;
                u32 physical{};
                if (!m.code_page(m.opaque, c, at, physical)) {
                    if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                    break;
                }
                const u64 store_key = (static_cast<u64>(static_cast<u32>(at)) << 32) | physical | (c.mode64() ? 1ull << 31 : 0);
                block *b = nullptr;
                {
                    const std::lock_guard held(lock);
                    if (auto found = blocks.find(store_key); found != blocks.end()) b = found->second.get();
                }
                if (b && b->cells) run_ci_once(c, rs, b);
                else if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                break;
            }
            case exit_kind::stale:
                c.stop("cached interpreter: a block's code at %016llx changed without icbi",
                       static_cast<unsigned long long>(c.regs.pc));
                break;
            case exit_kind::none:
                break;
        }
    }
    if (rs.budget > 0) ++tls.hot.runs_with_budget_left;
    return budget - static_cast<u64>(rs.budget > 0 ? rs.budget : 0);
}
