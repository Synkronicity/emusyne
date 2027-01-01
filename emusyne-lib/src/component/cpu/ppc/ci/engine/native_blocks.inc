void engine::chain_fpcr_back() { set_host_fpcr(tls.fpcr); }

// A page about to have code built from it.
void engine::note_built(u32 page) {
    if (!m.code_page_first) return;
    std::atomic<u64> &w = built_pages[page >> 6];
    const u64 bit = 1ull << (page & 63);
    if (!(w.load(std::memory_order_relaxed) & bit) && !(w.fetch_or(bit, std::memory_order_acq_rel) & bit)) m.code_page_first(m.opaque, page);
    std::atomic_thread_fence(std::memory_order_seq_cst); // (holds_code)
}

static bool code_check() {
    static const bool on = test_env("XBOX360_JIT_CODE_CHECK") && test_env("XBOX360_JIT_CODE_CHECK")[0] == '1';
    return on;
}

// Whether hot code is compiled by regions: where the x86-64 tier runs (XBOX360_JIT_REGIONS=0: by traces alone).
static bool regions_on() {
    static const bool on = !(test_env("XBOX360_JIT_REGIONS") && test_env("XBOX360_JIT_REGIONS")[0] == '0') && jit::x64_tier();
    return on;
}

// A block native from its first run (first_runs), without cells. Null where build() has to: keyed code, one the machine charges
// for, an instruction the emitter has no form for at its start, the fixed clock.
block *engine::build_native(core &c, u64 ea, u32 physical, bool sf) {
    if (!jit || jit_sync || verify || !traces || !free_layouts() || jit::cycle_tally || (sf && !(c.regs.msr & MSR_IR) && m.fold_keys) || charged(ea)) return nullptr;
    const u8 *ram = m.ram(m.opaque);
    if (!ram) return nullptr;
    const compile_timer timed{compile_ns};
    const compile_timer first_run_timed{build_ns};
    note_built(physical >> 12);
    first_trace.segments.resize(1);
    jit::trace_segment &g = first_trace.segments[0];
    g.ea = ea, g.physical = physical;
    g.words.clear(), g.io.clear();
    // Up to a branch, the page's end or 64 instructions.
    for (u32 at = physical; g.words.size() < 64;) {
        const u32 op = load_be32(ram + at), primary = op >> 26, xo = (op >> 1) & 0x3ff;
        g.words.push_back(op);
        g.io.push_back(io_page(at) && io_instructions.contains(at) && io_capable(op));
        if (regions_on() && primary == 18 && (op & 3) == 1) called.insert(static_cast<u32>(ea + 4 * (g.words.size() - 1)) + static_cast<u32>(static_cast<i32>((op & 0x03fffffc) << 6) >> 6));
        if (primary == 18 || primary == 16 || primary == 17 || (primary == 19 && (xo == 16 || xo == 528)) || !((at += 4) & 0xfff)) break;
    }
    auto b = std::make_unique<block>();
    b->runs = first_runs;
    first_trace.first = &b->runs, first_trace.first_exit = static_cast<u8>(exit_kind::hot);
    u32 ended_at = 0;
    auto nb = jit::compile_trace_x64(jit_layout, first_trace, sf, &ended_at, true);
    if (!nb) return nullptr;
    b->ea = ea, b->physical = physical, b->n = nb->n, b->sf = sf;
    b->serial = next_serial++;
    ++stats.blocks_built, ++stats.first_built;
    block *const raw = b.get();
    by_page[physical >> 12].push_back(raw);
    blocks[(static_cast<u64>(static_cast<u32>(ea)) << 32) | physical | (sf ? 1ull << 31 : 0)] = std::move(b);
    if (code_check())
        for (u32 i = 0; i < raw->n; ++i) raw->made_of.push_back({physical + 4 * i, g.words[i]});
    note_compiled(raw, std::move(nb), ended_at);
    return raw;
}

void engine::link_native(block *b) {
    // The CI's links to it: on to its native code.
    for (cell *l : b->links_in) __atomic_store_n(&l->p.raw, reinterpret_cast<u64>(b->native->P()), __ATOMIC_RELEASE);
    jit::native_block &nb = *b->native;
    const auto key_of = [](u64 ea, u32 physical, bool sf) {
        return (static_cast<u64>(static_cast<u32>(ea)) << 32) | physical | (sf ? 1ull << 31 : 0);
    };
    for (const auto &l : nb.links) {
        const u64 key = key_of(l.ea, l.physical, b->sf);
        if (l.physical >> 12 != nb.physical >> 12) {
            far_exits[l.physical >> 12][key].push_back({&nb, l.offset});
            if (auto f = blocks.find(key); f != blocks.end() && f->second->native) far_links_made += jit::link(nb, l.offset, *f->second->native);
            continue;
        }
        if (auto f = blocks.find(key); f != blocks.end() && f->second->native) {
            links_made += jit::link(nb, l.offset, *f->second->native);
            if (f->second->native->first) f->second->linked.emplace_back(&nb, l.offset);
        } else {
            pending_links[l.physical >> 12][key].emplace_back(&nb, l.offset);
        }
    }
    if (auto page = pending_links.find(b->physical >> 12); page != pending_links.end()) {
        if (auto p = page->second.find(key_of(b->ea, b->physical, b->sf)); p != page->second.end()) {
            for (const auto &[from, offset] : p->second) links_made += jit::link(*from, offset, nb);
            if (nb.first) b->linked.insert(b->linked.end(), p->second.begin(), p->second.end());
            page->second.erase(p);
        }
    }
    if (auto page = far_exits.find(b->physical >> 12); page != far_exits.end())
        if (auto p = page->second.find(key_of(b->ea, b->physical, b->sf)); p != page->second.end())
            for (const far_exit &e : p->second) far_links_made += jit::link(*e.from, e.offset, nb);
}

// A block going: its exits into other pages with it (a thread may still be in it: they lead to the dispatch).
void engine::drop_far_exits(jit::native_block &nb) {
    for (const auto &l : nb.links) {
        if (l.physical >> 12 == nb.physical >> 12) continue;
        jit::unlink(nb, l.offset);
        const auto page = far_exits.find(l.physical >> 12);
        if (page == far_exits.end()) continue;
        const auto target = page->second.find((static_cast<u64>(static_cast<u32>(l.ea)) << 32) | l.physical | (nb.sf ? 1ull << 31 : 0));
        if (target == page->second.end()) continue;
        std::erase_if(target->second, [&](const far_exit &e) { return e.from == &nb && e.offset == l.offset; });
        if (target->second.empty()) page->second.erase(target);
        if (page->second.empty()) far_exits.erase(page);
    }
}

// A block that got hot inside a run the loop does not look at (the CI's run after a guard, a block run once
// unpublished): its entry count passed HOT there and would never equal it again, so the block would never be
// compiled (CoD2's audio loop, 2026-12-21: 79,000 entries in the CI). Its next entry, in the loop, leaves hot again.
void engine::rearm_hot(core &c) {
    u32 physical{};
    if (!m.code_page(m.opaque, c, c.regs.pc, physical)) return;
    const u64 key = (static_cast<u64>(static_cast<u32>(c.regs.pc)) << 32) | physical | (c.mode64() ? 1ull << 31 : 0);
    const std::lock_guard held(lock);
    if (auto found = blocks.find(key); found != blocks.end() && !found->second->native_tried && found->second->cells) {
        found->second->cells[0].p.entry.unused = HOT - 1;
        ++stats.hot_rearmed;
    }
}

void engine::run_ci_once(core &c, run_state &rs, block *b) {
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
        step(c, rs);
    } else if (rs.exit == exit_kind::hot) {
        rearm_hot(c);
    }
}

void *engine::best_p(block *b) {
    if (jit && jit_sync && !jit_sync_hot && !b->native_tried && !charged(b->ea)) {
        b->native_tried = true;
        u32 ended_at = 0;
        const compile_timer timed{compile_ns};
        if (b->keyed) {
            jit::trace t;
            t.keyed = true;
            t.segments.push_back({b->ea, b->physical, b->jit_words, b->jit_io});
            note_compiled(b, jit::compile_trace(jit_layout, t, b->sf, &ended_at, free_layouts()), ended_at);
        } else
            note_compiled(b, jit::compile(jit_layout, b->jit_words, b->jit_io, b->ea, b->physical, b->sf, &ended_at, free_layouts()), ended_at);
    }
    return b->native ? b->native->P() : b->P();
}
