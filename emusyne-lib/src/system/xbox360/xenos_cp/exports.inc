// Whether an export shader's eA (its stream's base, format and count; the index aside: what lies past the count is dropped)
// takes nothing from a texture: each register's components followed through the steps.
static bool export_place_untextured(const UCODE::program &program) {
    std::array<u8, 128> from{}; // a register's components some texture reached
    u8 scalar_from = 0;         // the previous scalar's
    const auto taken = [&](const UCODE::alu::source &s, u32 component) {
        return s.temporary ? (from[s.index & 127] >> s.swizzle[component & 3]) & 1u : 0u;
    };
    // A loop's steps again until nothing more is reached (what one iteration leaves, the next reads), none of them clearing.
    std::vector<std::pair<size_t, bool>> loops; // each open one's start, and whether anything was reached since it last began
    for (size_t n = 0; n < program.steps.size(); ++n) {
        const auto &st = program.steps[n];
        if (st.what == UCODE::step::kind::loop_start) {
            loops.emplace_back(n, false);
            continue;
        }
        if (st.what == UCODE::step::kind::loop_end) {
            if (!loops.empty() && loops.back().second) n = loops.back().first, loops.back().second = false;
            else if (!loops.empty()) loops.pop_back();
            continue;
        }
        struct note_growth {
            const std::array<u8, 128> &now;
            const u8 &scalar;
            std::vector<std::pair<size_t, bool>> &loops;
            std::array<u8, 128> then = now;
            u8 scalar_then = scalar;
            ~note_growth() {
                if (now != then || scalar != scalar_then)
                    for (auto &l : loops) l.second = true;
            }
        } growth{from, scalar_from, loops};
        const bool always = st.guard < 0 && !st.predicated && !st.saved && loops.empty();
        if (st.what == UCODE::step::kind::vertex_fetch) {
            if (always) from[st.vfetch.dst_reg & 127] = 0;
        } else if (st.what == UCODE::step::kind::texture_fetch) {
            from[st.tfetch.dst_reg & 127] = 0xf;
        } else if (st.what == UCODE::step::kind::alu) {
            const auto &a = st.op;
            // A component of the result from the same one of each source, for the operations that go component by component.
            const bool alone = a.vector_op <= UCODE::V_CND_GT;
            u8 each = 0;
            for (u32 k = 0; k < 4; ++k)
                for (const auto &s : a.src) each |= static_cast<u8>(taken(s, k) << k);
            const u8 vector = alone ? each : each ? 0xf : 0;
            // (The previous scalar's, in the operations that take it: add, multiply, multiply 2, subtract, retain.)
            const bool previous = a.scalar_op == 1 || a.scalar_op == 3 || a.scalar_op == 4 || a.scalar_op == 26 || a.scalar_op == UCODE::S_RETAIN_PREV;
            u8 scalar = previous || !always ? scalar_from : 0;
            for (const auto *s : {&a.scalar_a, &a.scalar_b})
                if (s->temporary && ((from[s->index & 127] >> (s->component & 3)) & 1)) scalar = 0xf;
            scalar_from = scalar;
            const u8 v = vector & a.vector_mask, w = scalar & a.scalar_mask;
            if (a.exporting) {
                if (a.vector_dest == 32 && ((v | w) & ~2u)) return false;
                continue;
            }
            u8 &to = from[a.vector_dest & 127];
            to = always ? static_cast<u8>((to & ~a.vector_mask) | v) : static_cast<u8>(to | v);
            u8 &also = from[a.scalar_dest & 127];
            also = always ? static_cast<u8>((also & ~a.scalar_mask) | w) : static_cast<u8>(also | w);
        }
    }
    return true;
}

bool core::gpu_export(u32 initiator, u32 dma_base, u32 dma_size, bool verify, bool &done, char *why, size_t why_size) {
    done = false;
    const auto &program = loaded[0]->program;
    // XBOX360_EXPORT_LOG: why each shader's are the CPU's, at its first of each reason.
    static const bool told = test_env("XBOX360_EXPORT_LOG") != nullptr;
    const auto cpus = [&](const char *reason) {
        static std::set<std::pair<u64, const char *>> said;
        if (told && said.insert({loaded[0]->hash, reason}).second)
            std::fprintf(stderr, "[xenos export] vs %016llx by the CPU: %s\n", static_cast<unsigned long long>(loaded[0]->hash), reason);
        return true;
    };
    // What the command processor itself reads: made here, the GPU's would be waited for (land_pending).
    if (!verify && std::find(exports_read_here.begin(), exports_read_here.end(), loaded[0]->hash) != exports_read_here.end())
        return cpus("its results are read by the command processor");
    // Textures: 2D ones sampled as they are. (XBOX360_EXPORT_TEXTURES=0: none, such a shader the CPU's, as before 2026-12-16.)
    static const bool no_textures = test_env("XBOX360_EXPORT_TEXTURES") && test_env("XBOX360_EXPORT_TEXTURES")[0] == '0';
    bool textured = false;
    if (UCODE::exports_in_loop(program)) return cpus("an export inside a loop");
    for (const auto &st : program.steps) {
        if (st.what != UCODE::step::kind::texture_fetch) continue;
        if (no_textures || st.tfetch.query || st.tfetch.dimension != 1 || st.tfetch.register_gradients) return cpus("a texture fetch other than of a 2D texture");
        textured = true;
    }
    // Where the exports go is read from a trial over RAM as it is (below): not from a texture.
    if (textured && !export_place_untextured(program)) return cpus("where it writes may come from a texture");
    export_run er;
    er.vs = &program;
    er.met = UCODE::guards_met(program, std::span<const u32, UCODE::BOOL_COUNT>(file.data() + UCODE::BOOL_BASE, UCODE::BOOL_COUNT));
    er.file = file.data();
    er.ram = port.ram;
    er.ram_size = port.ram_size;
    er.initiator = initiator;
    er.dma_base = dma_base;
    er.dma_size = dma_size;
    std::vector<std::array<u32, 4>> trial;
    std::vector<u32> indices;
    er.trial = &trial;
    er.indices = &indices;
    std::vector<std::pair<u32, u32>> written;
    u64 vertices = 0;
    char trial_why[240]{};
    // What the trial cannot run, the CPU's path meets (and says) itself.
    if (!run_memory_exports(er, written, vertices, trial_why, sizeof trial_why) || trial.empty() || indices.empty()) return cpus(trial_why[0] ? "its trial run failed" : "its trial run exported nothing");
    for (const auto &t : trial)
        if (t != trial[0]) return cpus("its first and last vertices' streams differ");
    const u32 x = trial[0][0], count = trial[0][2] & 0x7fffff, size = trial[0][3];
    const u64 begin = (4ull * (x & 0x3fffffff)) & 0x1fffffffull, bytes = u64{count} * size;
    if (!bytes || begin + bytes > port.ram_size || bytes > (64u << 20) || (begin & 3)) return cpus("its stream's range");
    // Indices from memory a pending resolve covers: the CPU's path (which puts them into RAM first).
    if (((initiator >> 6) & 3) == 0) {
        const u32 index_bytes = ((initiator >> 11) & 1) ? 4 * (initiator >> 16) : 2 * ((initiator >> 16) + 1);
        const u32 at = dma_base & 0x1ffffffcu;
        for (const auto &p : pending)
            if (p.begin < at + index_bytes && p.end > at) return true;
    }
    // A small one by the CPU (its vertices together: ~1.5 ns a step each): the GPU's is waited for at once (below), with every
    // draw before it, ~7 ms each in Halo 3, twice a picture. XBOX360_EXPORT_CPU_STEPS=n: up to n steps times vertices (0: none).
    static const u64 cpu_steps = test_env("XBOX360_EXPORT_CPU_STEPS") ? std::strtoull(test_env("XBOX360_EXPORT_CPU_STEPS"), nullptr, 0) : 1000000;
    // (But the GPU's where the CPU would wait for the GPU: what it reads, or writes over, still to land or kept there.)
    const auto on_gpu = [&](u64 at, u64 size_of) {
        return std::any_of(pending.begin(), pending.end(), [&](const pending_surface &p) {
            return at < p.end && at + size_of > p.begin && (!p.kept || any_page_kept(std::max<u64>(at, p.begin), std::min<u64>(at + size_of, p.end)));
        });
    };
    bool waits = on_gpu(begin, bytes);
    for (const auto &st : program.steps) {
        if (waits || no_textures) break;
        if (st.what == UCODE::step::kind::vertex_fetch)
            waits = on_gpu(file[render_command::FETCH_BASE + 2 * st.vfetch.slot] & 0x1ffffffcu, file[render_command::FETCH_BASE + 2 * st.vfetch.slot + 1] & 0x3fffffcu);
        else if (st.what == UCODE::step::kind::texture_fetch) {
            const u32 *t = file.data() + render_command::FETCH_BASE + 6 * st.tfetch.slot;
            waits = on_gpu(t[1] & 0x1ffff000u, surface_bytes(t[1] & 0x3f, ((t[0] >> 22) & 0x1ff) * 32, ((t[2] >> 13) & 0x1fff) + 1, t[0] >> 31));
        }
    }
    if (no_textures) waits = false;
    if (!verify && !waits && u64{program.steps.size()} * indices.size() <= cpu_steps) return cpus("small, and nothing of the GPU's to wait for");
    // Kept on the GPU where draws sample what it writes: whole pages. XBOX360_EXPORT_KEEP=0: none.
    static const bool keeps = !(test_env("XBOX360_EXPORT_KEEP") && test_env("XBOX360_EXPORT_KEEP")[0] == '0');
    const auto sampled = std::ranges::find(exports_sampled, loaded[0]->hash, &sampled_export::hash);
    const bool keep = keeps && !verify && keep_resolves && !keep_paused && !keep_over_budget && port.keep_pages && !((begin | bytes) & 0xfff) &&
                      sampled != exports_sampled.end() && (sampled->kept < 32 || sampled->released * 4 < sampled->kept);
    render_command ec;
    std::vector<std::pair<u32, u32>> over;
    for (u32 round = 0;; ++round) {
        if (!capture_export(file.data(), port.ram, port.ram_size, loaded[0], initiator, static_cast<u32>(begin), static_cast<u32>(bytes), indices, ec,
                            why, why_size, &pending, keep))
            return false;
        if (!ec.needs_settle) break;
        // A stream or the destination in a pending resolve: put into RAM (kept ones released, others
        // waited for), then captured again; past a few rounds, the CPU's path.
        if (round >= 4) return true;
        const u32 b = ec.needs_settle_begin, e = ec.needs_settle_end;
        // An older picture's surface where it writes: its bytes taken over on the GPU. (Just Cause 2 exports into the memory one
        // of its targets was resolved into, each picture: 1 MB put into RAM, the command processor waiting for it, to be
        // written over.) XBOX360_EXPORT_OVER=0: into RAM, as before.
        static const bool take_over = !(test_env("XBOX360_EXPORT_OVER") && test_env("XBOX360_EXPORT_OVER")[0] == '0');
        if (take_over && keep_resolves && !verify && b == begin && e == begin + bytes && leave_to_export(begin, begin + bytes, over)) continue;
        // XBOX360_EXPORT_SETTLES=from (a debugging aid): each from that frame on, and the pending resolves there (the first 60).
        static const u64 settles_from = test_env("XBOX360_EXPORT_SETTLES") ? std::strtoull(test_env("XBOX360_EXPORT_SETTLES"), nullptr, 0) : ~0ull;
        if (static u32 told = 0; frame.load(std::memory_order_relaxed) >= settles_from && told < 60) {
            ++told;
            std::fprintf(stderr, "[xenos export] frame %llu: %s, %08x-%08x (its destination %08x-%08x):", static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                         ec.needs_settle_why, b, e, static_cast<u32>(begin), static_cast<u32>(begin + bytes));
            for (const auto &p : pending)
                if (p.begin < e && p.end > b)
                    std::fprintf(stderr, " %08x-%08x (region %u, serial %llu%s%s)", p.begin, p.end, p.region, static_cast<unsigned long long>(p.serial),
                                 p.kept ? ", kept" : "", p.hollow ? ", hollow" : "");
            std::fprintf(stderr, "\n");
        }
        if (keep_resolves && !release_kept(b & ~0xfffu, e > ~0xfffu ? ~0u : (e + 0xfff) & ~0xfffu, why, why_size, 2)) return false;
        bool unkept = false;
        for (const auto &p : pending) unkept |= !p.kept && p.begin < e && p.end > b;
        if (unkept && !settle_pending(ec.needs_settle_why, why, why_size)) return false;
    }
    report_unmodelled("xenos CP", "a vertex shader's memory export run on the GPU: its stream's whole range (base, count times element size) "
                                  "pending until the batch retires");
    ec.rare_to_set().export_over = std::move(over);
    ec.export_verify = verify;
    ec.retired_seen = retired_seen;
    ec.serial = ++resolve_serial;
    if (ec.gpu_memory) {
        ec.rare_to_set().export_over.clear(); // its copy carries on from theirs: none to let go
        done = true;
        ++sampled->kept;
        return keep_export(ec, why, why_size);
    }
    if (!verify) {
        pending_surface p;
        p.serial = ec.serial;
        p.begin = static_cast<u32>(begin);
        p.end = static_cast<u32>(begin + bytes);
        p.region = ++region_count;
        p.exported = true;
        p.exporter = loaded[0]->hash;
        pending.change([&](std::vector<pending_surface> &list) { written_over(list, p.begin, p.end); });
        pending.push_back(p);
        jsm::g_ram_write_log.note(port.ram + begin, static_cast<size_t>(bytes));
        if (!jsm::g_ram_write_log.active()) textures.forget_reads();
    }
    done = true;
    if (verify) {
        export_to_verify = std::move(ec);
        return true;
    }
    commands.push_back(std::move(ec));
    batch_resolves = true;
    jobs_unsettled = true;
    static const u32 per_batch = [] {
        const char *n = test_env("XBOX360_RESOLVE_BATCH");
        return n ? std::max<u32>(1, static_cast<u32>(std::strtoul(n, nullptr, 10))) : 8u;
    }();
    // Handed over at once, then left to land as a resolve read back into RAM does: the fences after it wait for it
    // (data_job), and what reads its destination before. (Until 2026-12-16 waited for here, with everything before it: Just
    // Cause 2 had stopped in its first cutscene with them left in a batch nothing handed over; its three a picture, each
    // waited for, held the command processor 0.7 of each second.) XBOX360_EXPORT_ASYNC=0: waited for here; 1: not handed
    // over at once.
    static const char async = test_env("XBOX360_EXPORT_ASYNC") ? test_env("XBOX360_EXPORT_ASYNC")[0] : '2';
    // XBOX360_EXPORT_DELAY_MS=n (a test's): each GPU export n ms slower, as the CPU's path took (does
    // a game's behaviour follow its pace).
    static const long delay_ms = test_env("XBOX360_EXPORT_DELAY_MS") ? std::atol(test_env("XBOX360_EXPORT_DELAY_MS")) : 0;
    if (delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    if (async == '0') return settle_pending("a memory export on the GPU", why, why_size);
    if (++resolves_held >= per_batch || async != '1' || batch_full()) flush_batch(5);
    return true;
}

// A memory export whose destination stays on the GPU: recorded as a kept resolve is (draw_packet), with no picture of its own.
bool core::keep_export(render_command &c, char *why, size_t why_size) {
    c.keep = true;
    pending_surface p;
    p.serial = c.serial;
    p.frame = frame.load(std::memory_order_relaxed);
    p.gpu = p.kept = true;
    p.begin = c.export_begin;
    p.end = c.export_begin + c.export_bytes;
    p.exporter = loaded[0]->hash;
    if (pending.size() > 48 && !(resolve_serial & 15) && !tidy_pending(c, why, why_size)) return false;
    std::vector<u32> taken;
    port.keep_pages(port.context, p.begin, p.end, p.serial, &taken);
    // Pages the CPU had taken back from the copy this one is carried on from: RAM's bytes go over the copy's.
    for (const u32 page : taken) {
        auto &b = c.rare_to_set().taken_pages.emplace_back();
        b.address = page << 12;
        std::memcpy(b.bytes.data(), port.ram + b.address, b.bytes.size());
    }
    // (A store that landed between the capture and the pages' trapping, as a resolve's: draw_packet.)
    if (auto &then = c.memory[static_cast<size_t>(c.export_memory)]; !then.bytes.empty() && u64{then.address} + then.bytes.size() <= port.ram_size &&
        std::memcmp(then.bytes.data(), port.ram + then.address, then.bytes.size())) {
        std::memcpy(then.bytes.data(), port.ram + then.address, then.bytes.size());
        captures_renewed.fetch_add(1, std::memory_order_relaxed);
    }
    if (c.dest_left) ++exports_in_place;
    commands.push_back(std::move(c));
    batch_resolves = true;
    jobs_unsettled = true;
    // Its region: every one it overlaps or touches joined, as the renderer joins its copies (place_resolve).
    p.region = ++region_count;
    std::vector<u32> joined;
    for (const auto &q : pending)
        if (q.gpu && q.begin <= p.end && q.end >= p.begin) joined.push_back(q.region);
    pending.change([&](std::vector<pending_surface> &list) {
        for (auto &q : list)
            if (std::find(joined.begin(), joined.end(), q.region) != joined.end()) q.region = p.region;
        written_over(list, p.begin, p.end);
    });
    const auto same = std::find_if(pending.begin(), pending.end(), [&](const pending_surface &q) { return q.begin == p.begin && q.gpu && !q.hollow; });
    if (same == pending.end()) pending.push_back(p);
    else {
        p.end = std::max(p.end, same->end);
        pending.change([&](std::vector<pending_surface> &list) { list[static_cast<size_t>(same - pending.begin())] = p; });
    }
    ++exports_kept;
    static const u32 per_batch = [] {
        const char *n = test_env("XBOX360_RESOLVE_BATCH");
        return n ? std::max<u32>(1, static_cast<u32>(std::strtoul(n, nullptr, 10))) : 8u;
    }();
    if (++resolves_held >= per_batch || batch_full()) flush_batch(5);
    return true;
}
