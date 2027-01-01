std::unique_ptr<native_block> compile_trace_direct(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout) {
#if !defined(__aarch64__)
    return nullptr; // the direct tier emits AArch64 code
#endif
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (!alloc || !L.ready || t.segments.empty() || t.segments[0].words.empty()) return nullptr;
    // XBOX360_JIT_DUMP_SITE=address (hex): a trace holding that address printed, instruction by
    // instruction, each time one is compiled (to read what native code was made from).
    static const u64 dump_at = [] {
        const char *v = test_env("XBOX360_JIT_DUMP_SITE");
        return v ? std::strtoull(v, nullptr, 16) : 0ull;
    }();
    bool dump_hit = false;
    if (dump_at) {
        bool hit = false;
        for (const trace_segment &ts : t.segments) hit |= dump_at >= ts.ea && dump_at < ts.ea + 4 * ts.words.size();
        dump_hit = hit;
        if (hit) {
            // One write, so traces compiled at once on other threads do not interleave.
            std::string out;
            char line[160];
            std::snprintf(line, sizeof line, "[jit dump] a trace of %zu segments%s:\n", t.segments.size(), t.loops ? ", a loop" : "");
            out += line;
            for (size_t s = 0; s < t.segments.size(); ++s) {
                const trace_segment &ts = t.segments[s];
                for (size_t i = 0; i < ts.words.size(); ++i) {
                    char text[96];
                    PPC::disassemble(ts.words[i], ts.ea + 4 * i, text, sizeof text);
                    std::snprintf(line, sizeof line, "[jit dump] s%zu %08llx %08x %s\n", s, static_cast<unsigned long long>(ts.ea + 4 * i), ts.words[i], text);
                    out += line;
                }
            }
            std::fputs(out.c_str(), stderr);
        }
    }
    // A loop: built once to learn its registers, then for real with them held across its back edges
    // where they all fit in the pool (XBOX360_JIT_NO_LOOP_REGS=1: never).
    static const bool no_loop_regs = test_env("XBOX360_JIT_NO_LOOP_REGS") != nullptr;
    // The exact layout, no FP or VMX anywhere in it: no guard stores (XBOX360_JIT_ALL_GUARDED=1:
    // every block has them, as before); kicks take the budget, which reaches every native block
    // alike. Free running's layout: every block has its guard, its one check.
    static const bool all_guarded = test_env("XBOX360_JIT_ALL_GUARDED") != nullptr;
    bool guarded = free_layout || all_guarded || !g_jit_guards.kick_budget;
    for (const trace_segment &ts : t.segments)
        for (u32 w : ts.words) guarded = guarded || maybe_fp_or_vec(w);
    const loop_plan *keep = nullptr;
    loop_plan plan;
    if (t.loops && !no_loop_regs) {
        compile_pass(L, t, sf, nullptr, nullptr, &plan, guarded, free_layout);
        if (plan.closed_loop && !plan.evicted && std::popcount(plan.touched) <= static_cast<int>(POOL_SIZE)) keep = &plan;
    }
    auto nb = compile_pass(L, t, sf, ends_at_op, keep, nullptr, guarded, free_layout);
    // XBOX360_JIT_DUMP_CODE=folder: with XBOX360_JIT_DUMP_SITE, the native code made for it too
    // (<first ea>_<n>.bin, for a disassembler).
    if (static const char *folder = test_env("XBOX360_JIT_DUMP_CODE"); dump_hit && folder && nb) {
        static std::atomic<u32> made{0};
        char path[512];
        std::snprintf(path, sizeof path, "%s/%08llx_%u.bin", folder, static_cast<unsigned long long>(t.segments[0].ea), made.fetch_add(1));
        if (FILE *f = std::fopen(path, "wb")) {
            std::fwrite(nb->code, 1, nb->code_bytes, f);
            std::fclose(f);
        }
    }
    return nb;
}

std::unique_ptr<native_block> compile_pass(const layout &L, const trace &t, bool sf, u32 *ends_at_op, const loop_plan *keep,
                                           loop_plan *dry, bool guarded, bool free_layout) {
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    compiler c(L, sf);
    c.keyed = t.keyed;
    c.guarded = guarded;
    c.free = free_layout;
    static const bool entry_units = test_env("XBOX360_JIT_UNIT_GUARDS") && test_env("XBOX360_JIT_UNIT_GUARDS")[0] == '0';
    c.unit_guards = guarded && !entry_units;
    buffer &a = c.a;
    // The entry. Exact: the budget into its register (a link enters one instruction on, the budget
    // live), the block's guard where it has one (its page patched in at the end), then the CI's
    // budget charge for the first segment. Free running: its count from 0 (a link enters one
    // instruction on, the count live), every block's guard, the first segment's count.
    u32 guard_at = ~0u, charge = ~0u, bail = ~0u;
    // Free running: no guard for a short block of integer instructions that leaves through bclr or
    // bcctr (a lone blr, an epilogue's few loads): its only way out is a lookup into a block with
    // one, so a kick waits a block at most, and it needs no FP or VMX context. (A blr whose LR is its
    // own address would spin with no guard: no compiler makes one.) XBOX360_JIT_ALL_GUARDS=1: every
    // block has one, as before 2026-12-12.
    bool no_guard = false;
    if (free_layout && t.segments.size() == 1 && !t.segments[0].words.empty() && t.segments[0].words.size() <= 4) {
        static const bool all_guards = test_env("XBOX360_JIT_ALL_GUARDS") != nullptr;
        const std::vector<u32> &w = t.segments[0].words;
        const op_entry *last = PPC::decode(w.back());
        // Unconditional (BO's "branch always": no fall-through, so no static exit that a cycle of
        // links could pass through), no LK.
        no_guard = !all_guards && last && (last->id == op_id::bclr || last->id == op_id::bcctr) && !(w.back() & 1) &&
                   ((w.back() >> 21) & 0x14) == 0x14;
        for (size_t i = 0; no_guard && i < w.size(); ++i) {
            const op_entry *e = PPC::decode(w[i]);
            const bool branch = e && (e->id == op_id::b || e->id == op_id::bc || e->id == op_id::bclr || e->id == op_id::bcctr);
            no_guard = e && keeps_cr(e->id, w[i]) && !(branch && i + 1 < w.size()) &&
                       !(i < t.segments[0].io.size() && t.segments[0].io[i]);
        }
    }
    if (free_layout) {
        if (cycle_tally) a.movz(BUD, 0, 0);
        if (!no_guard) guard_at = a.pos(), a.str_off(ZR, RS, 4096 * (1 + G_EVENT), 8);
        if (cycle_tally) charge = a.pos(), a.sub_imm(BUD, BUD, 0); // patched with the first segment's count
    } else {
        a.ldr_off(BUD, RS, L.rs_budget, 8);
        if (guarded) guard_at = a.pos(), a.str_off(ZR, RS, 4096 * (1 + G_EVENT), 8);
        charge = a.pos();
        a.subs_imm(BUD, BUD, 0); // patched with the first segment's count
        bail = a.b_cond(MI);
    }
    // The census: the instructions to run at rs_native, and this block's executions (the block from
    // the code's header, OWNER_BEFORE_CODE bytes before the first instruction).
    std::vector<std::pair<u32, u32>> census_adds; // (position, segment)
    if (L.census) {
        a.ldr_off(T0, RS, L.rs_native, 8);
        census_adds.push_back({a.pos(), 0});
        a.add_imm(T0, T0, 0);
        a.str_off(T0, RS, L.rs_native, 8);
        a.adr(T1, -static_cast<i32>(a.pos() * 4 + OWNER_BEFORE_CODE));
        a.ldr_off(T1, T1, 0, 8);
        a.ldr_off(T2, T1, executions_offset(), 8);
        a.add_imm(T2, T2, 1);
        a.str_off(T2, T1, executions_offset(), 8);
    }
    if (L.profile) {
        a.mov_imm(T0, t.segments[0].ea & 0xffffffffu);
        a.str_off(T0, CPU, L.profile_pc, 4);
    }
    // The window: x21 arrives holding the CI's cell pointer.
    a.ldr_off(WIN, RS, L.rs_window, 8);
    c.trace_start = t.segments[0].ea;
    c.whole = &t;
    c.loop_pre = c.loop_label = a.pos();
    if (!t.tails.empty()) c.tails = &t.tails;
    if (keep) {
        // The loop's registers loaded, those it writes dirty from here (written back wherever it
        // leaves); its head past the loads.
        for (u32 r = 0; r < 32; ++r)
            if (keep->touched >> r & 1) c.R(r);
        c.dirty = keep->written & keep->touched;
        c.loop_keep = true;
        c.head_loaded = c.loaded;
        c.head_dirty = c.dirty;
        std::memcpy(c.head_host, c.host, sizeof c.host);
        c.loop_label = a.pos();
    }
    std::vector<native_block::segment> segs;
    std::vector<std::pair<u32, u32>> seg_charges; // (position, segment)
    u32 n = 0;
    bool closed = false, stopped = false;
    u64 cia = t.segments[0].ea;
    for (u32 s = 0; s < t.segments.size() && !closed && !stopped; ++s) {
        const trace_segment &ts = t.segments[s];
        c.seg = s;
        c.has_follow = s + 1 < t.segments.size();
        c.follow_ea = c.has_follow ? t.segments[s + 1].ea : 0;
        c.loop_back = t.loops && !c.has_follow;
        c.link_ok = can_link() && !no_links();
        cia = ts.ea;
        segs.push_back({ts.ea, ts.physical, 0});
        c.d1_vbase = false; // the page check below takes D1
        if (s > 0 && (ts.ea >> 12) != (t.segments[s - 1].ea >> 12) && (!t.mappings_followed || looks_at_pages())) {
            // Into another page: on only where this context's slot there holds the code the trace
            // was built from (code_tag); else out through the dispatch, which takes the miss, the
            // TLB's fault or another block as the CI would.
            a.mov_imm(D0, ts.ea);
            a.add_uxtw(D1, AP, D0, 1);
            a.ldr_off(D1, D1, 0, 8);
            a.ldr_off(T0, D1, 0, 8);
            a.mov_imm(T1, code_tag(ts.physical, sf));
            a.cmp(T0, T1);
            c.aside(a.b_cond(NE), [&] {
                c.write_back();
                c.dispatch(ts.ea, false, false, false);
            });
        }
        if (s > 0 && !free_layout) {
            // The segment's charge, as a block's entry makes it; out at its start where the budget
            // is spent (the registers to memory).
            seg_charges.push_back({a.pos(), s});
            a.subs_imm(BUD, BUD, 0);
            const u32 ok = a.b_cond(PL);
            seg_charges.push_back({a.pos(), s}); // spent: the charge given back
            a.add_imm(BUD, BUD, 0);
            c.write_back();
            c.store_pc(T0, ts.ea);
            a.mov_imm(T0, L.exit_budget);
            a.str_off(T0, RS, L.rs_exit, 1);
            c.leave();
            a.bind(ok, a.pos());
        }
        if (s > 0 && free_layout && cycle_tally) {
            seg_charges.push_back({a.pos(), s});
            a.sub_imm(BUD, BUD, 0); // its count
        }
        if (s > 0 && L.census) {
            a.ldr_off(T0, RS, L.rs_native, 8);
            census_adds.push_back({a.pos(), s});
            a.add_imm(T0, T0, 0);
            a.str_off(T0, RS, L.rs_native, 8);
        }
        if (s > 0 && L.profile) {
            a.mov_imm(T0, ts.ea & 0xffffffffu);
            a.str_off(T0, CPU, L.profile_pc, 4);
        }
        // XBOX360_JIT_SEG_FORGET=1: each later segment starts with no FPR or VR cached, as a block's
        // entry does (to bisect: CoD2's screen-bounds loop, 0x8238BF34).
        static const bool seg_forget = test_env("XBOX360_JIT_SEG_FORGET") != nullptr;
        if (s > 0 && seg_forget) {
            c.vclean();
            c.vforget();
            c.d1_vbase = false;
        }
        for (u32 i = 0; i < ts.words.size(); ++i) {
            c.pieces_in_reach();
            const bool io = i < ts.io.size() && ts.io[i];
            c.cur_spec = io && i < ts.specs.size() ? ts.specs[i] : io_spec{};
            if (c.unit_guards) c.unit_guard(ts.words[i], i);
            const compiler::result r = io ? c.emit_io(ts.words[i], cia, i) : c.emit(ts.words[i], cia, i);
            if (r == compiler::result::end_before) {
                if (ends_at_op) *ends_at_op = ts.words[i];
                stopped = true;
                break;
            }
            ++n;
            ++segs[s].n;
            if (r == compiler::result::end_after) {
                closed = true;
                break;
            }
            cia = sf ? cia + 4 : ((cia + 4) & 0xffffffffull);
            if (r == compiler::result::follow) break;
        }
    }
    if (dry) {
        dry->touched = c.touched;
        dry->written = c.written;
        dry->evicted = c.evicted;
        dry->closed_loop = c.went_round;
        return nullptr;
    }
    if (n == 0) return nullptr;
    if (!closed) {
        // Native code stops before an instruction: on, through the aperture, to the block there.
        c.write_back();
        c.dispatch(cia);
    }
    c.place_pieces(false);
    // The side tails its exits go on into, out of line: each a segment of its own (its count, and
    // the exact layout's budget check, as a later segment's), from nothing cached (every exit wrote
    // its registers back), ending as its last instruction does. Their own exits dispatch.
    if (!c.tail_jumps.empty()) {
        c.tails = nullptr;
        std::vector<u32> tail_at(t.tails.size(), ~0u);
        for (const auto &[jump, k] : c.tail_jumps) {
            if (tail_at[k] == ~0u) {
                const side_tail &tl = t.tails[k];
                tail_at[k] = a.pos();
                c.forget_all();
                const u32 s = static_cast<u32>(segs.size());
                c.seg = s;
                c.has_follow = c.loop_back = false;
                c.follow_ea = 0;
                c.link_ok = can_link() && !no_links();
                segs.push_back({tl.ea, tl.physical, 0});
                if (!free_layout) {
                    seg_charges.push_back({a.pos(), s});
                    a.subs_imm(BUD, BUD, 0);
                    const u32 ok = a.b_cond(PL);
                    seg_charges.push_back({a.pos(), s}); // spent: the charge given back
                    a.add_imm(BUD, BUD, 0);
                    c.store_pc(T0, tl.ea);
                    a.mov_imm(T0, L.exit_budget);
                    a.str_off(T0, RS, L.rs_exit, 1);
                    c.leave();
                    a.bind(ok, a.pos());
                } else if (cycle_tally) {
                    seg_charges.push_back({a.pos(), s});
                    a.sub_imm(BUD, BUD, 0);
                }
                if (L.census) {
                    a.ldr_off(T0, RS, L.rs_native, 8);
                    census_adds.push_back({a.pos(), s});
                    a.add_imm(T0, T0, 0);
                    a.str_off(T0, RS, L.rs_native, 8);
                }
                if (L.profile) {
                    a.mov_imm(T0, tl.ea & 0xffffffffu);
                    a.str_off(T0, CPU, L.profile_pc, 4);
                }
                u64 tcia = tl.ea;
                bool tclosed = false;
                // Its units guarded afresh: it is reached from an exit anywhere on the path, before its stores or after.
                c.fp_on = c.vec_on = c.vec_moves = false;
                for (u32 i = 0; i < tl.words.size(); ++i) {
                    c.cur_spec = io_spec{};
                    if (c.unit_guards) c.unit_guard(tl.words[i], i);
                    const compiler::result r = c.emit(tl.words[i], tcia, i);
                    if (r == compiler::result::end_before) break;
                    ++segs[s].n;
                    if (r == compiler::result::end_after) {
                        tclosed = true;
                        break;
                    }
                    tcia = sf ? tcia + 4 : ((tcia + 4) & 0xffffffffull);
                }
                if (!tclosed) {
                    c.write_back();
                    c.dispatch(tcia);
                }
                ++side_tails_compiled;
                // XBOX360_JIT_TAIL_LOG=1: each tail as compiled, its block and instructions.
                static const bool tail_log = test_env("XBOX360_JIT_TAIL_LOG") != nullptr;
                if (tail_log) {
                    std::string line;
                    for (u32 i = 0; i < tl.words.size(); ++i) {
                        char text[96];
                        PPC::disassemble(tl.words[i], tl.ea + 4 * i, text, sizeof text);
                        line += std::string("; ") + text;
                    }
                    std::fprintf(stderr, "[jit tail] block %08llx (%s layout): tail %08llx, %u of %zu compiled%s\n",
                                 static_cast<unsigned long long>(t.segments[0].ea), free_layout ? "free" : "exact",
                                 static_cast<unsigned long long>(tl.ea), segs[s].n, tl.words.size(), line.c_str());
                }
            }
            a.bind(jump, tail_at[k]);
        }
    }
    // The charges (a segment's count), and the entry's bail: nothing has run, the CI's exit.
    const auto count = [](u32 v) { return (v & 0xfff) << 10; };
    if (charge != ~0u) a.patch(charge, a.w[charge] | count(segs[0].n));
    for (const auto &[at, s] : seg_charges) a.patch(at, a.w[at] | count(segs[s].n));
    for (const auto &[at, s] : census_adds) a.patch(at, a.w[at] | count(segs[s].n));
    for (u32 at : c.back_charges) a.patch(at, a.w[at] | count(segs[0].n));
    for (u32 at : c.back_refunds) a.patch(at, a.w[at] | count(segs[0].n));
    for (u32 at : c.back_census) a.patch(at, a.w[at] | count(segs[0].n));
    for (u32 at : c.back_counts) a.patch(at, a.w[at] | count(segs[0].n));
    // A mid-block exit's refund of what it did not run (free running: every entry, a link's too,
    // counts the first segment, so a refund never gives back what was not counted).
    for (const auto &r : c.refunds) a.patch(r[0], a.w[r[0]] | count(segs[r[2]].n - r[1] - 1)); // none free running without the tally
    if (!free_layout) {
        a.bind(bail, a.pos());
        const u32 bail_refund = a.pos();
        a.add_imm(BUD, BUD, 0);
        a.patch(bail_refund, a.w[bail_refund] | count(segs[0].n));
        a.mov_imm(T0, L.exit_budget);
        a.str_off(T0, RS, L.rs_exit, 1);
        c.leave();
    }

    // FP or VMX where the names said none: built again with guards (a safety net).
    if (!guarded && (c.uses_fp || c.uses_vec)) return compile_pass(L, t, sf, ends_at_op, keep, nullptr, true, free_layout);
    auto b = std::make_unique<native_block>();
    b->ea = t.segments[0].ea;
    b->physical = t.segments[0].physical;
    b->sf = sf;
    b->keyed = t.keyed;
    b->n = n;
    b->segments = std::move(segs);
    // Its units' guards inline where each unit it uses has one (a unit its emitters use that no store names, the entry's guard
    // for it, as before: a safety net).
    const bool inline_units = c.unit_guards && !(c.uses_fp && !c.fp_seen) && !(c.uses_vec && !c.vec_seen && !c.moves_seen);
    // XBOX360_JIT_UNIT_LOG=n (a debugging aid): the first n blocks whose units fell back to the entry's guard, and why.
    if (c.unit_guards && !inline_units) {
        static const long log_n = test_env("XBOX360_JIT_UNIT_LOG") ? std::strtol(test_env("XBOX360_JIT_UNIT_LOG"), nullptr, 10) : 0;
        static std::atomic<long> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < log_n) {
            std::string words;
            for (const auto &sg : t.segments)
                for (size_t i = 0; i < sg.words.size() && i < 24; ++i) {
                    char text[96];
                    PPC::disassemble(sg.words[i], sg.ea + 4 * i, text, sizeof text);
                    words += std::string("; ") + text;
                }
            std::fprintf(stderr, "[jit units] block %08llx: entry guard kept (uses fp %d guarded %d, vec %d guarded %d/%d)%s\n",
                         static_cast<unsigned long long>(t.segments[0].ea), c.uses_fp, c.fp_seen, c.uses_vec, c.vec_seen, c.moves_seen, words.c_str());
        }
    }
    b->page = inline_units ? G_EVENT : c.uses_fp ? (c.uses_vec ? G_FP_VEC : G_FP) : (c.uses_vec ? G_VEC : G_EVENT);
    // The entry's one guard store, str xzr, [x22, #4096 * (1 + page)], and the back edges' (free
    // running's), 8 bytes on.
    const u32 guard = 0xF9000000u | ((4096 * (1 + b->page)) / 8) << 10 | RS << 5 | ZR;
    if (guarded && guard_at != ~0u) a.patch(guard_at, guard);
    for (u32 at : c.back_guards) a.patch(at, guard + (1u << 10));
    b->guarded = guarded;
    b->free_layout = free_layout;
    b->entry_guard = !free_layout || guard_at != ~0u;
    b->sites = std::move(c.sites);
    b->calls = std::move(c.calls);
    b->call_slots = std::move(c.call_slots);
    b->flag_branches = c.flag_branches, b->bit_branches = c.bit_branches, b->reg_branches = c.reg_branches;
    b->specialized = c.specialized;
    b->use_r = std::move(c.use_r);
    b->use_w = std::move(c.use_w);
    b->way_out = c.way_out();
    b->links = std::move(c.links);
    a.literals();
    const size_t bytes = BEFORE_CODE + a.w.size() * 4;
    u8 *mem;
    {
        const std::lock_guard held(pool_lock);
        mem = code_alloc(bytes, alloc);
    }
    if (!mem) return nullptr;
    b->allocation = mem;
    b->allocation_bytes = static_cast<u32>(bytes);
    b->code = mem + BEFORE_CODE;
    b->code_bytes = static_cast<u32>(a.w.size() * 4);
    // Writable first (a process host's pool is not while executable: the MIR tier's seam thunk copy
    // may have made it executable in this same compile, before it declined to this tier).
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_WRITE_EXEC, alloc->user_data);
    put_before_code(*b, mem);
    std::memcpy(b->code, a.w.data(), b->code_bytes);
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_READ_EXEC, alloc->user_data);
    else __builtin___clear_cache(reinterpret_cast<char *>(mem), reinterpret_cast<char *>(mem + bytes));
    return b;
}
