// This thread's last compile's outcome (the watch's: the global tallies mix the compile threads').
thread_local const char *tl_outcome = "";
thread_local char tl_outcome_detail[160];
std::unique_ptr<native_block> compile_trace_mir(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout) {
    tl_outcome = "declined before compiling";
    tl_outcome_detail[0] = 0;
#if !defined(__aarch64__) && !defined(__x86_64__)
    return nullptr; // its pinned registers and preserve-none functions: AArch64's and x86-64's
#endif
    if (!L.ready || L.census || t.segments.empty() || t.segments[0].words.empty() || !ret_stub()) return nullptr;
    static const bool all_guarded = test_env("XBOX360_JIT_ALL_GUARDED") != nullptr;
    // No FP or VMX in this tier yet: a guard only for free running's events, or where kicks do not
    // take the budget (as compile_trace decides it, less FP and VMX's contexts).
    const bool guarded = free_layout || all_guarded || !g_jit_guards.kick_budget;
    MIR_context_t ctx = tls_mir.get();
    static std::atomic<u32> serial{0};
    const u32 id = serial.fetch_add(1, std::memory_order_relaxed);
    // Its time, however it ends (XBOX360_JIT_MIR_REPORT).
    struct timed {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~timed() {
            g_tallies.ns += static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        }
    } timer;
    // XBOX360_JIT_MIR_WATCH=lo,hi (hex): each compile whose trace holds an instruction in [lo, hi), and how it ended
    // (made, or the tally a decline counted, and where it stopped).
    // (Several ranges: lo,hi;lo,hi.)
    static const std::vector<std::pair<u64, u64>> watch = [] {
        std::vector<std::pair<u64, u64>> ranges;
        const char *v = test_env("XBOX360_JIT_MIR_WATCH");
        while (v && *v) {
            char *end = nullptr;
            const u64 a = std::strtoull(v, &end, 16);
            u64 b = a + 4;
            if (end && *end == ',') b = std::strtoull(end + 1, &end, 16);
            ranges.emplace_back(a, b);
            v = end && *end == ';' ? end + 1 : nullptr;
        }
        return ranges;
    }();
    bool watched = false;
    for (const trace_segment &sg : t.segments)
        for (const auto &[lo, hi] : watch)
            watched = watched || ((sg.ea & 0xffffffffull) < hi && (sg.ea & 0xffffffffull) + 4 * sg.words.size() > lo);
    struct watch_report {
        bool on;
        u32 id;
        const trace &tr;
        u32 *ends;
        u64 before[6];
        static void read(u64 *v) {
            v[0] = g_tallies.made, v[1] = g_tallies.refused, v[2] = g_tallies.framed, v[3] = g_tallies.recipe, v[4] = g_tallies.moved,
            v[5] = g_tallies.empty;
        }
        ~watch_report() {
            if (!on) return;
            u64 after[6];
            read(after);
            static const char *const names[6]{"made", "MIR refused", "framed", "recipe", "moved", "empty"};
            (void)names;
            std::string what = std::string(tl_outcome) + (tl_outcome_detail[0] ? std::string(" (") + tl_outcome_detail + ")" : "");
            std::fprintf(stderr, "[ppc-mir] watch #%u at %08llx: %zu segments, %zu words first; %s; stopped before op %u; segments", id,
                         static_cast<unsigned long long>(tr.segments[0].ea & 0xffffffffull), tr.segments.size(), tr.segments[0].words.size(),
                         what.empty() ? "nothing counted" : what.c_str(), ends ? *ends : 0u);
            for (const trace_segment &sg : tr.segments)
                std::fprintf(stderr, " %08llx+%zu", static_cast<unsigned long long>(sg.ea & 0xffffffffull), sg.words.size());
            std::fprintf(stderr, "\n");
            // The first few watched compiles' code (XBOX360_JIT_MIR_WATCH_DIS=n: that many).
            static std::atomic<int> shown{0};
            static const int show = test_env("XBOX360_JIT_MIR_WATCH_DIS") ? std::atoi(test_env("XBOX360_JIT_MIR_WATCH_DIS")) : 0;
            if (shown.fetch_add(1) < show)
                for (const trace_segment &sg : tr.segments)
                    for (size_t i = 0; i < sg.words.size(); ++i) {
                        char text[96];
                        const u64 ea = (sg.ea & 0xffffffffull) + 4 * i;
                        PPC::disassemble(sg.words[i], static_cast<u32>(ea), text, sizeof text);
                        std::fprintf(stderr, "[ppc-mir]   %08llx %08x %s\n", static_cast<unsigned long long>(ea), sg.words[i], text);
                    }
        }
    } watch_out{watched, id, t, ends_at_op, {}};
    if (watched) watch_report::read(watch_out.before);
    // Bisecting (XBOX360_JIT_SYNC=1 keeps the compiles' order from run to run): XBOX360_JIT_MIR_KEEP=a,b
    // keeps compiles a to b-1 only (by this number); XBOX360_JIT_MIR_LOG=1 prints each one made.
    static const std::pair<u32, u32> keep = [] {
        const char *v = test_env("XBOX360_JIT_MIR_KEEP");
        if (!v || !*v) return std::pair<u32, u32>{0, ~0u};
        char *end = nullptr;
        const u32 a = static_cast<u32>(std::strtoul(v, &end, 0));
        const u32 b = end && *end == ',' ? static_cast<u32>(std::strtoul(end + 1, nullptr, 0)) : a + 1;
        return std::pair<u32, u32>{a, b};
    }();
    static const bool log_made = test_env("XBOX360_JIT_MIR_LOG") != nullptr;
    // XBOX360_JIT_MIR_DUMP=n: compile n's MIR (each pass), its machine code's words and its sites to
    // stderr.
    static const i64 dump_id = [] {
        const char *v = test_env("XBOX360_JIT_MIR_DUMP");
        return v && *v ? static_cast<i64>(std::strtoll(v, nullptr, 0)) : -1;
    }();
    // XBOX360_JIT_MIR_DUMP=-2: the first 12 free-running compiles with a specialized device access.
    bool spec_trace = false;
    for (const auto &ts : t.segments)
        for (const io_spec &sp : ts.specs) spec_trace = spec_trace || sp.kind != io_spec::NONE;
    static std::atomic<u32> spec_dumps{0};
    // XBOX360_JIT_MIR_DUMP_AT=address (hex): the compiles of the trace starting there (free running's numbers vary).
    static const u64 dump_at = [] {
        const char *v = test_env("XBOX360_JIT_MIR_DUMP_AT");
        return v && *v ? std::strtoull(v, nullptr, 16) : ~0ull;
    }();
    // XBOX360_JIT_MIR_DUMP_OP=name: the first 3 compiles of traces holding that instruction.
    static const char *const dump_op = test_env("XBOX360_JIT_MIR_DUMP_OP");
    static std::atomic<u32> dump_op_count{0};
    bool has_dump_op = false;
    if (dump_op)
        for (const trace_segment &sg : t.segments)
            for (u32 w : sg.words)
                if (const op_entry *oe = PPC::decode(w); oe && std::string_view(oe->name) == dump_op) has_dump_op = true;
    const bool dumping = (has_dump_op && dump_op_count.fetch_add(1) < 3) || dump_id == static_cast<i64>(id) ||
                         (dump_at != ~0ull && (t.segments[0].ea & 0xffffffffull) == dump_at) ||
                         (dump_id == -2 && free_layout && spec_trace && spec_dumps.fetch_add(1, std::memory_order_relaxed) < 12);
    // A dump in one piece (compile threads print at once): into memory, out to stderr at the end.
    struct dump_buffer {
        char *buf = nullptr;
        size_t len = 0;
        FILE *f = nullptr;
        ~dump_buffer() {
            if (!f) return;
#if defined(_WIN32)
            // No open_memstream in Windows' C runtime: a temporary file, read back whole.
            std::fflush(f);
            const long bytes = std::ftell(f);
            std::rewind(f);
            buf = static_cast<char *>(std::malloc(bytes > 0 ? static_cast<size_t>(bytes) : 1));
            len = bytes > 0 && buf ? std::fread(buf, 1, static_cast<size_t>(bytes), f) : 0;
#endif
            std::fclose(f);
            static std::mutex m;
            const std::lock_guard held(m);
            if (buf) std::fwrite(buf, 1, len, stderr);
            std::fflush(stderr);
            std::free(buf);
        }
    } dump;
#if defined(_WIN32)
    // Straight to stderr (a temporary file is a system call the WHP VM cannot make; compile threads' dumps may mix).
    (void)dumping;
#else
    if (dumping) dump.f = open_memstream(&dump.buf, &dump.len);
#endif
    FILE *const dump_out = dump.f ? dump.f : stderr;
    if (id < keep.first || id >= keep.second) return nullptr;

    // Two passes, as the direct tier's loops: a dry one for where native code ends, each segment's
    // count and the registers the loop writes; then the real one with them known.
    std::vector<u32> counts;
    u32 loop_written = 0, loop_fwritten = 0, ended_at = 0;
    u64 loop_vwritten[2] = {0, 0};
    bool vec_used = false;
    // FP: its FPR variables only where the trace has an instruction FP's emitter might take; the
    // block's guard G_FP where the dry pass emitted one (then guarded whatever the layout).
    bool has_fp = false, fp_used = false;
    for (const trace_segment &ts : t.segments)
        for (const u32 w : ts.words)
            if (const op_entry *e = PPC::decode(w); e && e->name) {
                const std::string_view nm = e->name;
                has_fp |= nm[0] == 'f' || nm.starts_with("lf") || nm.starts_with("stf") || nm == "mffs" || nm == "mtfsf";
            }
    bool closed = false;
    std::unique_ptr<native_block> made;
    seen markers;
    std::vector<planned_site> sites;
    // Its link words (front::dispatch), at a fixed address the code holds: the native block keeps
    // them. Not under the cycle tally (a MIR block keeps no count to carry across a link).
    static constexpr u32 LINK_WORDS = 16;
    static const bool no_links = test_env("XBOX360_JIT_NO_LINKS") != nullptr;
    const bool linking = can_link() && !no_links && !cycle_tally;
    std::unique_ptr<u64[]> link_words;
    if (linking) link_words.reset(new u64[LINK_WORDS]());
    try {
        for (int pass = 0; pass < 2; ++pass) {
            const bool dry = pass == 0;
            char name[32];
            std::snprintf(name, sizeof name, "ppc%u_%d", id, pass);
            MIR_module_t module = MIR_new_module(ctx, name);
            MIR_item_t protos[5];
            {
                MIR_type_t r64 = MIR_T_I64;
                MIR_var_t args[4] = {{MIR_T_I64, "a", 0}, {MIR_T_I64, "b", 0}, {MIR_T_I64, "c", 0}, {MIR_T_I64, "d", 0}};
                for (u32 k = 0; k < 5; ++k) {
                    char pn[40];
                    std::snprintf(pn, sizeof pn, "%s_p%u", name, k);
                    protos[k] = MIR_new_proto_arr(ctx, pn, 1, &r64, k, args);
                }
            }
            MIR_item_t f = MIR_new_func(ctx, name, 0, nullptr, 0);
            front c(L, sf, free_layout, guarded || fp_used || vec_used, dry);
            c.page = fp_used ? (vec_used ? G_FP_VEC : G_FP) : (vec_used ? G_VEC : G_EVENT);
            c.ctx = ctx, c.f = f, c.fn = f->u.func;
            std::copy(std::begin(protos), std::end(protos), std::begin(c.protos));
            c.counts = counts;
            c.fn->aarch64_preserve_none_p = TRUE; // (the x86-64 backend's preserve-none JRET too)
            // Copied into the pool behind its prologue (x86-64: no rel32 call, no absolute address).
            c.fn->x86_position_independent_p = TRUE;
            // x30 is the loop's through the chain (the direct tier's exits, the CI's cells and the
            // exit stub return by it): kept over each call into C.
            c.fn->aarch64_seam_keeps_lr_p = TRUE;
            c.fn->machine_code_fault_store = on_fault_store;
            c.fn->machine_code_fault_store_data = nullptr;
            c.fn->machine_code_marker = on_marker;
            // Calls into C go through MIR's native seam thunks, which go with the context (remade
            // every RECYCLE compiles): each copied into the pool as MIR makes it, the code made to
            // call the copy. XBOX360_JIT_MIR_SEAMS=1 prints each (its words).
            c.fn->machine_code_seam_data = &tls_mir.seams;
            c.fn->machine_code_seam = [](void *data, void *code, size_t bytes, uint64_t live, size_t stack_args) {
                static const bool log_seams = test_env("XBOX360_JIT_MIR_SEAMS") != nullptr;
                void *kept = pool_keep(code, bytes);
                (*static_cast<std::unordered_map<void *, void *> *>(data))[code] = kept;
                if (!log_seams) return;
                std::fprintf(stderr, "[ppc-mir] seam thunk at %p, kept at %p (%zu bytes, live %#llx, %zu stack args):", code, kept,
                             bytes, static_cast<unsigned long long>(live), stack_args);
                for (size_t k = 0; k < bytes / 4; ++k) std::fprintf(stderr, "%s%08x", k % 8 ? " " : "\n  ", static_cast<const u32 *>(code)[k]);
                std::fprintf(stderr, "\n");
            };
            c.fn->machine_code_seam_target = [](void *data, void *thunk) -> void * {
                const auto &m = *static_cast<std::unordered_map<void *, void *> *>(data);
                const auto found = m.find(thunk);
                return found == m.end() ? nullptr : found->second; // none: MIR's error, the trace declined
            };
            c.fn->machine_code_marker_data = &markers;
            c.cpu = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "cpu", PIN_CPU);
            c.win = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "win", PIN_WIN);
            c.rs = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "rs", PIN_RS);
            // x23 the aperture, pinned for the CI's handlers this code jumps into (never written here).
            c.ap = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "ap", PIN_AP);
            // x15 the budget (exact). Free running it is no MIR value's either: a host's kick that
            // finds native code already leaving through the exit context zeroes x15 there
            // (jit_guards::kick_budget returns 0; emusyne-host's kick_by_budget), the direct tier's
            // budget register. A value of MIR's in x15 was lost at random (the guest's bugchecks in
            // free running, 2026-12-08).
            c.bud = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "bud", PIN_BUD);
            for (u32 r = 0; r < 32; ++r) {
                char gn[8];
                std::snprintf(gn, sizeof gn, "g%u", r);
                c.g[r] = MIR_new_func_reg(ctx, c.fn, MIR_T_I64, gn);
            }
            // The entry, the direct tier's layout so links enter and leave alike: the budget's load
            // into x15 (exact) and the guard are a prologue written before this code (place_mir), so
            // x15 arrives live. Here, exact: the first segment's charge, out at a bail where it is
            // spent (nothing has run).
            const MIR_label_t bail = c.label();
            c.link_ok = !dry && linking;
            c.link_words = link_words.get();
            c.link_cap = LINK_WORDS;
            c.first_physical = t.segments[0].physical;
            if (!free_layout) {
                const i64 n0 = counts.empty() ? 0 : counts[0];
                c.I3(MIR_SUB, c.R(c.bud), c.R(c.bud), c.K(n0));
                c.br3(MIR_BLT, bail, c.R(c.bud), c.K(0));
            }
            // The window (x21 arrives holding the CI's cell), the guest registers offered.
            c.I2(MIR_MOV, c.R(c.win), c.M(MIR_T_I64, L.rs_window, c.rs));
            // XBOX360_GUEST_PROFILE: the trace's address in core::profile_pc (at the entry, each later
            // segment and each round of a loop), as the direct tier's.
            if (L.profile) c.st(MIR_T_U32, L.profile_pc, c.cpu, c.KU(t.segments[0].ea & 0xffffffffull));
            // A loop's GPRs here, before its head (each iteration reads what the last left); else each
            // where the trace first names it (load_named).
            c.lazy = !t.loops;
            if (!c.lazy)
                for (u32 r = 0; r < 32; ++r) c.I2(MIR_MOV, c.R(c.g[r]), c.M(MIR_T_I64, L.gpr + 8 * r, c.cpu));
            if (has_fp && L.guards) {
                c.fp_vars = true;
                for (u32 r = 0; r < 32; ++r) {
                    char fname[8];
                    std::snprintf(fname, sizeof fname, "f%u", r);
                    c.fr[r] = MIR_new_func_reg(ctx, c.fn, MIR_T_D, fname);
                    c.I2(MIR_DMOV, c.R(c.fr[r]), c.M(MIR_T_D, L.fpr + 8 * r, c.cpu));
                }
            }
            c.head = c.label();
            c.bind(c.head);
            c.entry_at = c.head; // a VR's load goes before it
            c.trace_start = t.segments[0].ea;
            c.waits = waits_only(t);
            if (t.loops) { // the head's: what the loop writes, written back on any exit
                c.dirty = loop_written, c.fdirty = loop_fwritten;
                c.vdirty[0] = loop_vwritten[0], c.vdirty[1] = loop_vwritten[1];
                for (u32 k = 0; k < 128; ++k)
                    if (c.vdirty[k / 64] >> (k % 64) & 1) c.vget(k);
            }
            std::vector<native_block::segment> segs;
            u32 n = 0;
            bool stopped = false;
            closed = false;
            u64 cia = t.segments[0].ea;
            for (u32 s = 0; s < t.segments.size() && !closed && !stopped; ++s) {
                const trace_segment &ts = t.segments[s];
                c.seg = s;
                c.has_follow = s + 1 < t.segments.size();
                c.follow_ea = c.has_follow ? t.segments[s + 1].ea : 0;
                // XBOX360_JIT_MIR_NO_LOOPS=1: no back edges (a branch to the start leaves), to look for
                // a fault in free running's back-edge events.
                static const bool no_loops = test_env("XBOX360_JIT_MIR_NO_LOOPS") != nullptr;
                c.loop_back = t.loops && !c.has_follow && !no_loops;
                cia = ts.ea;
                segs.push_back({ts.ea, ts.physical, 0});
                if (s > 0 && L.profile) c.st(MIR_T_U32, L.profile_pc, c.cpu, c.KU(ts.ea & 0xffffffffull));
                if (s > 0 && (ts.ea >> 12) != (t.segments[s - 1].ea >> 12) && !t.mappings_followed) {
                    // Into another page: on only where this context's slot there holds the code the
                    // trace was built from (code_tag); else out through the dispatch.
                    const MIR_reg_t low = c.op2(MIR_MOV, c.KU(ts.ea & 0xffffffffull));
                    const MIR_reg_t p = c.op2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, c.ap, low, 2));
                    const MIR_reg_t tag = c.ld(MIR_T_I64, 0, p);
                    const MIR_label_t same = c.label();
                    c.br3(MIR_BEQ, same, c.R(tag), c.KU(code_tag(ts.physical, sf)));
                    c.write_back();
                    c.dispatch(ts.ea);
                    c.bind(same);
                }
                if (free_layout && block_count && s < counts.size())
                    c.st(MIR_T_I64, L.rs_count, c.rs, c.R(c.op3(MIR_SUB, c.R(c.ld(MIR_T_I64, L.rs_count, c.rs)), c.K(counts[s]))));
                if (s > 0 && !free_layout) {
                    // The segment's charge; out at its start where the budget is spent.
                    const i64 ns = s < counts.size() ? counts[s] : 0;
                    const MIR_label_t ok = c.label();
                    c.I3(MIR_SUB, c.R(c.bud), c.R(c.bud), c.K(ns));
                    c.br3(MIR_BGE, ok, c.R(c.bud), c.K(0));
                    c.I3(MIR_ADD, c.R(c.bud), c.R(c.bud), c.K(ns));
                    c.write_back();
                    c.leave_with(L.exit_budget, ts.ea);
                    c.bind(ok);
                }
                for (u32 i = 0; i < ts.words.size(); ++i) {
                    const bool io = i < ts.io.size() && ts.io[i];
                    c.cia = cia;
                    // XBOX360_JIT_MIR_FIND=name: each compile holding that instruction printed (to pick one
                    // for XBOX360_JIT_MIR_DUMP); "io" for a device access.
                    static const char *find = test_env("XBOX360_JIT_MIR_FIND");
                    if (find && !dry) {
                        const op_entry *fe = PPC::decode(ts.words[i]);
                        if ((io && !std::strcmp(find, "io")) || (fe && fe->name && !std::strcmp(find, fe->name)))
                            std::fprintf(stderr, "[ppc-mir] compile #%u: %s at %#llx\n", id, find, static_cast<unsigned long long>(cia));
                    }
                    c.cur_spec = io && i < ts.specs.size() ? ts.specs[i] : io_spec{};
                    c.load_named(ts.words[i]);
                    const front::result r = io ? c.emit_io(ts.words[i], i) : c.emit(ts.words[i], i);
                    if (r == front::result::end_before) {
                        ended_at = ts.words[i];
                        if (dry) g_tallies.ended(ended_at); // (every compile runs the dry pass)
                        stopped = true;
                        break;
                    }
                    ++n;
                    ++segs[s].n;
                    if (r == front::result::end_after) {
                        closed = true;
                        break;
                    }
                    cia = sf ? cia + 4 : ((cia + 4) & 0xffffffffull);
                    if (r == front::result::follow) break;
                }
            }
            if (!closed && n) {
                // Native code stops before an instruction: on, through the aperture, to the block there.
                c.write_back();
                c.dispatch(cia);
            }
            if (!free_layout) {
                c.bind(bail);
                c.I3(MIR_ADD, c.R(c.bud), c.R(c.bud), c.K(counts.empty() ? 0 : counts[0]));
                c.st(MIR_T_U8, L.rs_exit, c.rs, c.K(L.exit_budget));
                c.leave();
            }
            MIR_finish_func(ctx);
            MIR_finish_module(ctx);
            if (dumping) {
                std::fprintf(dump_out, "[ppc-mir] compile #%u pass %d:\n", id, pass);
                MIR_output_item(ctx, dump_out, f);
            }
            if (dry) {
                MIR_remove_module(ctx, module);
                if (n == 0) {
                    ++g_tallies.empty;
                    tl_outcome = "declined: empty";
                    if (ends_at_op) *ends_at_op = ended_at;
                    return nullptr;
                }
                counts.clear();
                for (const auto &sg : segs) counts.push_back(sg.n);
                loop_written = c.written;
                loop_fwritten = c.fwritten;
                loop_vwritten[0] = c.vwritten[0], loop_vwritten[1] = c.vwritten[1];
                fp_used = c.uses_fp;
                vec_used = c.uses_vec;
                continue;
            }
            // The real pass: generated, its sites from the markers, its code into the pool.
            MIR_load_module(ctx, module);
            MIR_link(ctx, MIR_set_gen_interface, nullptr);
            const u32 *code = static_cast<const u32 *>(c.fn->machine_code);
            const size_t len = c.fn->machine_code_len;
            sites = std::move(c.sites);
            // x86-64: position-independent as MIR made it (x86_position_independent_p); AArch64: no
            // pc-relative call or literal (plain_body).
            if (!code || !len || (!X86_HOST && !plain_body(code, len / 4))) {
                MIR_remove_module(ctx, module);
                ++g_tallies.framed;
                tl_outcome = "declined: framed";
                return nullptr;
            }
            made = std::make_unique<native_block>();
            native_block &b = *made;
            b.ea = t.segments[0].ea;
            b.physical = t.segments[0].physical;
            b.sf = sf;
            b.n = n;
            b.segments = std::move(segs);
            b.page = c.page;
            b.guarded = guarded || fp_used || vec_used;
            b.free_layout = free_layout;
            b.mir = true;
            b.links = std::move(c.links);
            if (!b.links.empty()) b.link_words = std::move(link_words);
            // The prologue before MIR's code, the direct tier's entry: exact, the budget's load
            // (ldr x15, [x22, #rs_budget]); then the guard where it has one (str xzr, [x22, #4096 *
            // (1 + G_EVENT)]). A link enters past the load, and past the guard where covered.
            std::vector<u8> bytes;
            const auto put32 = [&](u32 v) {
                for (int k = 0; k < 4; ++k) bytes.push_back(static_cast<u8>(v >> (8 * k)));
            };
            const bool prologue_guard = guarded || fp_used || vec_used;
            if (X86_HOST) {
                // mov rbx, [r14 + rs_budget]; mov qword [r14 + 4096 * (1 + page)], 0; free running, mov rax, [r13 + leave];
                // mov [r14 + rax + 4096 * page], rax.
                if (!free_layout) bytes.insert(bytes.end(), {0x49, 0x8B, 0x9E}), put32(static_cast<u32>(L.rs_budget));
                if (prologue_guard && free_layout) {
                    bytes.insert(bytes.end(), {0x49, 0x8B, 0x84, 0x25}), put32(L.leave - static_cast<u32>(CPU_PAST));
                    bytes.insert(bytes.end(), {0x49, 0x89, 0x84, 0x06}), put32(4096u * c.page);
                    b.guard_bytes = 16;
                } else if (prologue_guard) bytes.insert(bytes.end(), {0x49, 0xC7, 0x86}), put32(4096u * (1 + c.page)), put32(0);
                // MIR's code at a 16-byte boundary, as MIR laid it out: its constants' SSE operands are aligned ones
                // (the pool's blocks are). The padding's NOPs run where the prologue does, and a link's entry past
                // the prologue lands in them.
                static constexpr u8 nops[9][9]{{0x90},
                                               {0x66, 0x90},
                                               {0x0F, 0x1F, 0x00},
                                               {0x0F, 0x1F, 0x40, 0x00},
                                               {0x0F, 0x1F, 0x44, 0x00, 0x00},
                                               {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00},
                                               {0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00},
                                               {0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
                                               {0x66, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00}};
                while (bytes.size() % 16) {
                    const size_t n = std::min<size_t>(9, 16 - bytes.size() % 16);
                    bytes.insert(bytes.end(), nops[n - 1], nops[n - 1] + n);
                }
            } else {
                if (!free_layout) put32(0xF9400000u | (static_cast<u32>(L.rs_budget / 8) << 10) | (22u << 5) | 15u);
                if (prologue_guard) put32(0xF9000000u | ((4096u * (1 + c.page) / 8) << 10) | (22u << 5) | 31u);
            }
            const u32 prologue = static_cast<u32>(bytes.size());
            bytes.insert(bytes.end(), reinterpret_cast<const u8 *>(code), reinterpret_cast<const u8 *>(code) + len);
            // Each access (and back edge) occurrence: its recipe, the one of its id nearest before it.
            for (const access_seen &a : markers.accesses) {
                if (a.id >= sites.size()) continue;
                const recipe_seen *best = nullptr, *after = nullptr;
                for (const recipe_seen &r : markers.recipes) {
                    if (r.id == a.id && r.offset <= a.offset && (!best || r.offset > best->offset)) best = &r;
                    if (r.id == a.id + front::AFTER && r.offset > a.offset && (!after || r.offset < after->offset)) after = &r;
                }
                const planned_site &ps = sites[a.id];
                // Each register where the recipe found it, still there after the access: else a
                // fault at the access would read what MIR put there in between.
                const auto same = [](const MIR_op_t &x, const MIR_op_t &y) {
                    if (x.mode == MIR_OP_VAR || y.mode == MIR_OP_VAR) return x.mode == y.mode && x.u.var == y.u.var;
                    if (x.mode == MIR_OP_VAR_MEM || y.mode == MIR_OP_VAR_MEM)
                        return x.mode == y.mode && x.u.var_mem.base == y.u.var_mem.base && x.u.var_mem.index == y.u.var_mem.index &&
                               x.u.var_mem.disp == y.u.var_mem.disp && x.u.var_mem.scale == y.u.var_mem.scale;
                    const bool xk = x.mode == MIR_OP_INT || x.mode == MIR_OP_UINT, yk = y.mode == MIR_OP_INT || y.mode == MIR_OP_UINT;
                    return xk && yk && x.u.u == y.u.u;
                };
                // An after-marker at the access's own offset (MIR folded the marked operand into an instruction past it):
                // the places exactly where the access is, the recipe itself.
                const recipe_seen *at_access = nullptr;
                for (const recipe_seen &r : markers.recipes)
                    if (r.id == a.id + front::AFTER && r.offset == a.offset) at_access = &r;
                if (at_access && at_access->where.size() == ps.order.size()) best = after = at_access;
                bool agree = best && after && best->where.size() == after->where.size();
                for (size_t k = 0; agree && k < best->where.size(); ++k) agree = same(best->where[k], after->where[k]);
                if (watch_out.on && best && !after) {
                    long nearest = -1;
                    for (const recipe_seen &r : markers.recipes)
                        if (r.id == a.id + front::AFTER) nearest = static_cast<long>(r.offset);
                    std::fprintf(stderr, "[ppc-mir] watch #%u: site %u has no after-marker past its access (recipe +%zu, access +%zu, "
                                         "an after-marker at +%ld)\n", id, a.id, static_cast<size_t>(best->offset), static_cast<size_t>(a.offset), nearest);
                }
                // (Watched: which key moved, from where to where.)
                if (!agree && watch_out.on && best && after && best->where.size() == after->where.size() && watch_out.id < 0x7fffffff) {
                    const auto where = [](const MIR_op_t &o) {
                        char b[48];
                        if (o.mode == MIR_OP_VAR) std::snprintf(b, sizeof b, "hr%u", static_cast<unsigned>(o.u.var));
                        else if (o.mode == MIR_OP_VAR_MEM) std::snprintf(b, sizeof b, "[hr%u%+lld]", static_cast<unsigned>(o.u.var_mem.base), static_cast<long long>(o.u.var_mem.disp));
                        else if (o.mode == MIR_OP_INT || o.mode == MIR_OP_UINT) std::snprintf(b, sizeof b, "#%llx", static_cast<unsigned long long>(o.u.u));
                        else std::snprintf(b, sizeof b, "mode%d", static_cast<int>(o.mode));
                        return std::string(b);
                    };
                    for (size_t k = 0; k < best->where.size(); ++k)
                        if (!same(best->where[k], after->where[k]))
                            std::fprintf(stderr, "[ppc-mir] watch #%u: site %u key %u %s -> %s (code +%zu, access +%zu, after +%zu)\n", id, a.id,
                                         k < sites[a.id].order.size() ? sites[a.id].order[k] : 999u, where(best->where[k]).c_str(),
                                         where(after->where[k]).c_str(), static_cast<size_t>(best->offset), static_cast<size_t>(a.offset),
                                         static_cast<size_t>(after->offset));
                }
                if (!best || best->where.size() != ps.order.size() || !agree) {
                    tl_outcome = best && best->where.size() == ps.order.size() ? "declined: a site's registers moved" : "declined: a site with no recipe";
                    std::snprintf(tl_outcome_detail, sizeof tl_outcome_detail, "site %u, instruction %u of segment %u", a.id, ps.instruction, ps.segment);
                    MIR_remove_module(ctx, module);
                    ++(best && best->where.size() == ps.order.size() ? g_tallies.moved : g_tallies.recipe);
                    return nullptr;
                }
                site s{static_cast<u32>(a.offset) + prologue, ps.instruction, ps.segment, ps.dirty, {}};
                std::memset(s.host, 0xff, sizeof s.host);
                for (size_t k = 0; k < ps.order.size(); ++k) {
                    const MIR_op_t &w = best->where[k];
                    const u32 r = ps.order[k];
                    // An FPR: in a NEON register (V0 is MIR's hard register 32), through the site's
                    // vector map; else (a frame slot, a constant) declined.
                    // MIR's hard registers: AArch64 x0-x30 then V0-V31 from 32; x86-64 rax-r15 then XMM0-15 from 16.
                    constexpr u32 FIRST_VECTOR = X86_HOST ? 16 : 32, VECTORS = X86_HOST ? 16 : 32, GPRS = X86_HOST ? 16 : 31;
                    // In the native frame (spilled): a slot at its base register (the stack or frame pointer).
                    const bool in_frame = w.mode == MIR_OP_VAR_MEM && w.u.var_mem.base < GPRS && w.u.var_mem.index == MIR_NON_VAR &&
                                          w.u.var_mem.disp >= INT32_MIN && w.u.var_mem.disp <= INT32_MAX;
                    if (r >= front::FKEY && in_frame) {
                        s.vslots.push_back({static_cast<u8>(r >= front::VKEY ? r - front::VKEY : r), static_cast<u8>(w.u.var_mem.base),
                                            static_cast<i32>(w.u.var_mem.disp)});
                        continue;
                    }
                    if (r < front::FKEY && in_frame) {
                        s.host[r] = site::STACK;
                        s.slots.push_back({static_cast<u8>(r), static_cast<u8>(w.u.var_mem.base), static_cast<i32>(w.u.var_mem.disp)});
                        continue;
                    }
                    if (r >= front::FKEY) {
                        if (w.mode != MIR_OP_VAR || w.u.var < FIRST_VECTOR || w.u.var >= FIRST_VECTOR + VECTORS || s.vcount >= sizeof s.vkey) {
                            tl_outcome = "declined: a site's FPR/VR not in a vector register or frame slot";
                            std::snprintf(tl_outcome_detail, sizeof tl_outcome_detail, "key %u, mode %d var %u base %u index %u disp %lld, %u vector keys", r,
                                          static_cast<int>(w.mode), w.mode == MIR_OP_VAR ? static_cast<unsigned>(w.u.var) : 0u,
                                          w.mode == MIR_OP_VAR_MEM ? static_cast<unsigned>(w.u.var_mem.base) : 0u,
                                          w.mode == MIR_OP_VAR_MEM ? static_cast<unsigned>(w.u.var_mem.index) : 0u,
                                          w.mode == MIR_OP_VAR_MEM ? static_cast<long long>(w.u.var_mem.disp) : 0ll, static_cast<unsigned>(s.vcount));
                            MIR_remove_module(ctx, module);
                            ++g_tallies.recipe;
                            return nullptr;
                        }
                        s.vkey[s.vcount] = static_cast<u8>(r >= front::VKEY ? r - front::VKEY : r);
                        s.vhost[s.vcount++] = static_cast<u8>(w.u.var - FIRST_VECTOR);
                        continue;
                    }
                    if (w.mode == MIR_OP_VAR && w.u.var < GPRS) s.host[r] = static_cast<u8>(w.u.var);
                    else if (w.mode == MIR_OP_INT || w.mode == MIR_OP_UINT) {
                        s.host[r] = site::CONSTANT;
                        s.constants.push_back({static_cast<u8>(r), w.u.u});
                    } else {
                        tl_outcome = "declined: a site's GPR not in a register, frame slot or constant";
                        std::snprintf(tl_outcome_detail, sizeof tl_outcome_detail, "key %u, mode %d", r, static_cast<int>(w.mode));
                        MIR_remove_module(ctx, module);
                        ++g_tallies.recipe;
                        return nullptr;
                    }
                }
                b.sites.push_back(std::move(s));
            }
            if (dumping) {
                std::fprintf(dump_out, "[ppc-mir] compile #%u code (%zu bytes, the prologue's first):", id, bytes.size());
                for (size_t k = 0; k < bytes.size(); ++k) std::fprintf(dump_out, "%s%02x", k % 32 ? " " : "\n  ", bytes[k]);
                std::fprintf(dump_out, "\n");
                for (const site &s : b.sites) {
                    std::fprintf(dump_out, "  site at +%u: segment %u instruction %u, dirty %llx:", s.code_offset, s.segment,
                                 s.instruction, static_cast<unsigned long long>(s.dirty));
                    for (u32 r = 0; r < 32; ++r) {
                        if (!(s.dirty >> r & 1)) continue;
                        if (s.host[r] == site::CONSTANT) {
                            for (const auto &[reg, value] : s.constants)
                                if (reg == r) std::fprintf(dump_out, " r%u=%#llx", r, static_cast<unsigned long long>(value));
                        } else
                            std::fprintf(dump_out, " r%u:x%u", r, s.host[r]);
                    }
                    std::fprintf(dump_out, "\n");
                }
            }
            if (!place_code(b, bytes.data(), bytes.size())) {
                MIR_remove_module(ctx, module);
                return nullptr;
            }
            MIR_remove_module(ctx, module);
        }
    } catch (const mir_refused &e) {
        static std::atomic<u32> told{0};
        if (told.fetch_add(1) < 8) std::fprintf(stderr, "[ppc-mir] a trace at %#llx declined: %s\n", static_cast<unsigned long long>(t.segments[0].ea), e.what());
        tls_mir.abandon();
        ++g_tallies.refused;
        tl_outcome = "refused by MIR";
        return nullptr;
    }
    if (ends_at_op) *ends_at_op = closed ? 0 : ended_at;
    ++g_tallies.made;
    tl_outcome = closed ? "made, a closed loop" : "made";
    {
        const op_entry *e = ended_at ? PPC::decode(ended_at) : nullptr;
        std::snprintf(tl_outcome_detail, sizeof tl_outcome_detail, "%u instructions, ends before %s", made->n, e && e->name ? e->name : "nothing");
    }
    if (log_made)
        std::fprintf(stderr, "[ppc-mir] #%u at %#llx: %u instructions, %zu segments%s, %zu sites\n", id,
                     static_cast<unsigned long long>(made->ea), made->n, made->segments.size(), t.loops ? ", a loop" : "",
                     made->sites.size());
    return made;
}
