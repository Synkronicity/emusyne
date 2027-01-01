// ---- --fuzz ----
// Random programs through the x86-64 tier (compile_trace_x64), on AArch64 through the direct one, against the interpreter: a trace of one to five segments
// (branches followed taken and not, calls and their returns, side exits, a loop back to its start), in either mode and
// layout, its registers and memory random. Where a page of its data is trapped, the native run faults at its first access
// there: the state the fault's site gives goes on in the interpreter (as engine's native faults do). A program that
// differs is made smaller, its instructions one by one taken out while it still differs, and printed.
// (AArch64: without the x86-64 tier's counted blocks, first code, unit guards and asking a thread to leave.)
struct fuzzer {
#if defined(__x86_64__)
    static constexpr bool X64 = true, TRAPS = true;
#elif defined(__APPLE__)
    static constexpr bool X64 = false, TRAPS = true;
#else
    static constexpr bool X64 = false, TRAPS = false; // (Linux's fault context: its SIMD registers not read here)
#endif
    static u64 host_page() {
#if defined(_WIN32)
        return 4096;
#else
        static const u64 bytes = static_cast<u64>(getpagesize());
        return bytes;
#endif
    }
    struct rng {
        u64 s;
        u64 next() {
            u64 z = (s += 0x9e3779b97f4a7c15ull);
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
            return z ^ (z >> 31);
        }
        u32 below(u32 n) { return static_cast<u32>(next() % n); }
        bool chance(u32 percent) { return below(100) < percent; }
    };
    struct program {
        PPC::jit::trace t;
        std::vector<u32> ends;
        bool sf{}, free{};
        u64 state{}; // the registers' and memory's seed
        int trap{-1}; // the pointer whose page faults
        int rounds{-1}; // free running: the loop's rounds before the thread is asked to leave it
        i64 budget{1'000'000};
        bool counted{}; // free running, its blocks counted (jit::block_count)
        bool page_gone{}; // a page the program goes on into is not the one it was compiled from
        u32 unit_off{}; // the unit whose guard's page faults (jit::G_FP, G_VEC; 0 neither)
        u64 lr{};
        std::vector<u32> calls; // where its calls go: functions that return at once
        bool real{}; // a game's region: it ends where the interpreter first leaves it
    };
    // At a function it calls: back from it.
    static bool returned(const program &p, PPC::core &cpu) {
        if (cpu.stopped || std::find(p.calls.begin(), p.calls.end(), static_cast<u32>(cpu.regs.pc)) == p.calls.end()) return false;
        cpu.regs.pc = cpu.regs.lr & ~3ull;
        return true;
    }
    static constexpr u32 NOP = 0x60000000u, POINTERS = 28, INDICES = 26, EXITS = START_ADDRESS + 0x7000;
    static constexpr u32 DATA[4] = {0x00110000u, 0x00230000u, 0x90350000u, 0xa0470000u};

    std::vector<const PPC::op_entry *> pool;
    bool first{}; // --first: blocks alone, as a first run compiles them (jit::trace::first)
    bool regions{}; // --regions: whole functions' blocks (jit::trace::flow)
    static inline i32 runs = 0x7fffffff;
    bool nans{}; // the programs with a NaN in them reported too (its bits may differ rightly)
    std::string only; // names wanted, by prefix (comma separated)
    u64 programs{}, instructions{}, differ{}, by_nan{}, faults{}, declined{}, given_up{};

    static bool memory_op(std::string_view n) { return n[0] == 'l' || n.starts_with("st") || n == "dcbz"; }
    void make_pool() {
        std::map<std::string, const PPC::op_entry *> found;
        rng r{1};
        for (u32 primary = 0; primary < 64; ++primary)
            for (u32 low = 0; low < 2048; ++low)
                for (u32 k = 0; k < 6; ++k)
                    if (const PPC::op_entry *e = PPC::decode(primary << 26 | (static_cast<u32>(r.next()) & 0x03fff800u) | low); e && e->name) found[e->name] = e;
        static constexpr const char *without[] = {"b",    "bc",   "bclr",  "bcctr", "sc",      "rfid",   "hrfid",  "rfi",  "tw",       "twi", "td", "tdi",
                                                  "mfmsr", "mtmsr", "mtmsrd", "mftb",  "hostcall", "isync",  "mtspr",  "mfspr"};
        for (const auto &[name, e] : found) {
            if (std::any_of(std::begin(without), std::end(without), [&](const char *w) { return name == w; })) continue;
            if (!only.empty()) {
                bool wanted = false;
                std::istringstream names(only);
                for (std::string one; std::getline(names, one, ',');) wanted = wanted || name.starts_with(one);
                if (!wanted) continue;
            }
            pool.push_back(e);
        }
        roundings = std::ranges::any_of(pool, [](const PPC::op_entry *e) { return std::string_view(e->name) == "mtfsf"; });
        std::printf("fuzz: %zu instructions in the pool\n", pool.size());
    }
    static std::unique_ptr<PPC::jit::native_block> compile(const program &p) {
        u32 ended = 0;
#if defined(__x86_64__)
        return PPC::jit::compile_trace_x64(shared().L, p.t, p.sf, &ended, p.free);
#else
        write_mode(true);
        auto nb = PPC::jit::compile_trace(shared().L, p.t, p.sf, &ended, p.free);
        write_mode(false);
        return nb;
#endif
    }
    bool wide_reservations{};
    bool roundings{};
    u32 instruction(rng &r, bool sf) {
        for (;;) {
            if (r.chance(4)) { // mfspr or mtxer
                const u32 spr = r.below(3) ? 8 + r.below(2) : 1, rd = r.below(24);
                if (spr == 1 && r.chance(50)) return 31u << 26 | rd << 21 | (spr & 31) << 16 | 467 << 1;
                return 31u << 26 | rd << 21 | (spr & 31) << 16 | 339 << 1;
            }
            // The rounding changed as compiled code does it (mtfsf 7, from a register that holds the mode, below).
            if (r.chance(4) && roundings) return 63u << 26 | 1u << 17 | (28 + r.below(4)) << 11 | 711u << 1;
            const PPC::op_entry *e = pool[r.below(static_cast<u32>(pool.size()))];
            const std::string_view name = e->name;
            // (A reservation of one width taken up by a store of the other is nothing a program may do.)
            if (name == (wide_reservations ? "lwarx" : "ldarx") || name.starts_with(wide_reservations ? "stwcx" : "stdcx")) continue;
            u32 op = static_cast<u32>(r.next());
            const auto field = [&](u32 shift, u32 v) { op = (op & ~(31u << shift)) | v << shift; };
            // Registers from a few, so that they meet.
            const u32 span = r.chance(50) ? 6 : 24;
            if (memory_op(name)) {
                field(21, name[0] == 'l' && name[1] != 'v' && !name.starts_with("lf") ? r.below(span) : r.below(24));
                const bool update = name.back() == 'u' || name.ends_with("ux");
                const bool indexed = (e->mask & 0x7feu) == 0x7feu || (e->match >> 26) == 31 || (e->match >> 26) == 4;
                const bool no_base = !update && r.chance(15); // (rA 0: the index, or the displacement, by itself)
                field(16, no_base ? 0 : POINTERS + r.below(4));
                if (indexed) field(11, no_base ? POINTERS + r.below(4) : INDICES + r.below(2));
                else op = (op & ~0xffffu) | (static_cast<u32>(static_cast<i32>(r.below(512)) - (no_base ? 0 : 256)) & 0xffff);
            } else if (name[0] == 'v') {
                if (r.chance(70)) field(21, r.below(6)), field(16, r.below(6)), field(11, r.below(6)), field(6, r.below(6));
            } else {
                const bool any = name.starts_with("cmp") || name.starts_with("fcmp") || name.starts_with("cr") || name.starts_with("mcrf");
                if (!any) {
                    field(21, r.below(span)), field(16, r.below(name[0] == 'f' ? 24 : span));
                    if (r.chance(60)) field(11, r.below(span));
                } else if (r.chance(70) && !name.starts_with("cr")) field(16, r.below(span)), field(11, r.below(span));
            }
            if (name.starts_with("vupk") && name.ends_with("sb128")) op = (op & ~0x001f0420u) | (r.chance(50) ? 0x420u : 0u); // (vA 0 or 0x60)
            op = (op & ~e->mask) | e->match;
            const PPC::op_entry *d = PPC::decode(op);
            if (!d || d != e) continue;
            // One the tier has, by itself.
            program one;
            one.sf = sf;
            one.t.segments.push_back({START_ADDRESS, 0x100000u, {op}, {false}, {}});
            if (!compile(one)) continue;
            return op;
        }
    }
    static u32 bc(u32 bo, u32 bi, u32 from, u32 to) { return 16u << 26 | bo << 21 | bi << 16 | ((to - from) & 0xfffcu); }
    // A function's saves or restores: std or ld of one register after another.
    static void saves(rng &r, std::vector<u32> &to) {
        const u32 count = 3 + r.below(9), first = r.below(26 - count), base = POINTERS + r.below(4), what = r.chance(50) ? 62u : 58u;
        const u32 at = (r.below(64) * 8 + (r.chance(20) ? 4 : 0)) & 0xffff;
        for (u32 k = 0; k < count; ++k) to.push_back(what << 26 | (first + k) << 21 | base << 16 | ((at + 8 * k) & 0xfffc));
    }
    // LR or CTR into a register, others between that leave it alone, and back, as a function keeps its return; or CTR set to a small
    // count, as before a loop.
    void moves(rng &r, bool sf, std::vector<u32> &to) {
        const u32 spr = 8 + r.below(2), kept = r.below(24);
        const auto move = [&](u32 number) { return 31u << 26 | kept << 21 | spr << 16 | number << 1; };
        if (spr == 9 && r.chance(50)) {
            to.push_back(14u << 26 | kept << 21 | (1 + r.below(6))); // li
            to.push_back(move(467));
            return;
        }
        to.push_back(move(339));
        for (u32 n = r.below(4); n;) {
            const u32 op = instruction(r, sf);
            const bool to_spr = op >> 26 == 31 && (op >> 1 & 0x3ff) == 467;
            if ((op >> 21 & 31) == kept || (op >> 16 & 31) == kept || to_spr) continue;
            to.push_back(op), --n;
        }
        to.push_back(move(467));
    }
    // A small function as a region folds it in: one to four blocks, on or forward, each way out a return; LR left alone.
    struct callee {
        std::vector<PPC::jit::trace_segment> blocks;
        std::vector<PPC::jit::block_flow> flow; // `taken` RETURNS: to where it was called from
    };
    static constexpr i32 RETURNS = 1000;
    static inline u64 folds{};
    callee make_callee(rng &r, bool sf, u32 ea) {
        const u32 count = 1 + r.below(4);
        callee f;
        std::vector<std::vector<u32>> bodies(count);
        std::vector<u32> at(count + 1, ea);
        for (u32 k = 0; k < count; ++k) {
            for (u32 n = r.below(5); n; --n) bodies[k].push_back(instruction(r, sf));
            if (r.chance(15)) saves(r, bodies[k]);
            at[k + 1] = at[k] + 4 * (static_cast<u32>(bodies[k].size()) + 1);
        }
        for (u32 k = 0; k < count; ++k) {
            const u32 here = at[k + 1] - 4, bi = r.chance(70) ? r.below(4) : r.below(32);
            static constexpr u32 forms[] = {12, 4, 16, 18, 8, 0};
            PPC::jit::block_flow w;
            u32 word;
            const u32 kind = k + 1 == count ? 0 : r.below(4);
            if (kind == 0) word = 0x4e800020u, w.taken = RETURNS;
            else if (kind == 1) word = 0x4c000020u | forms[r.below(6)] << 21 | bi << 16, w.taken = RETURNS, w.next = static_cast<i32>(k) + 1;
            else if (kind == 2) word = instruction(r, sf), w.next = static_cast<i32>(k) + 1;
            else {
                const u32 to = k + 1 + r.below(count - k - 1);
                word = bc(forms[r.below(6)], bi, here, at[to]), w.taken = static_cast<i32>(to), w.next = static_cast<i32>(k) + 1;
            }
            bodies[k].push_back(word);
            PPC::jit::trace_segment g;
            g.ea = at[k], g.physical = at[k] - START_ADDRESS + 0x100000u, g.io.assign(bodies[k].size(), false), g.words = std::move(bodies[k]);
            f.blocks.push_back(std::move(g)), f.flow.push_back(w);
        }
        return f;
    }
    // --regions: a region (jit::trace::flow), its blocks one after another in memory, branches between them any way, laid out in
    // another order now and then. Its loops end by CTR or by a condition, or the program is given up.
    program make_region(u64 seed) {
        rng r{seed};
        program p;
        p.free = r.chance(75), p.sf = r.chance(25);
        wide_reservations = r.chance(50);
        p.state = r.next();
        p.trap = r.chance(30) ? static_cast<int>(r.below(4)) : -1;
        p.rounds = p.free && r.chance(35) ? static_cast<int>(r.below(6)) : -1;
        p.counted = p.free && r.chance(50);
        if (p.counted && r.chance(25)) p.unit_off = 1 + r.below(2);
        if (!p.free && r.chance(50)) p.budget = r.below(200); // (spent on the way: out at a block's start)
        p.lr = EXITS + 0x800;
        p.ends.push_back(EXITS + 0x800);
        p.t.mappings_followed = r.chance(50);
        const u32 count = 2 + r.below(r.chance(30) ? 14 : 6), longest = r.chance(60) ? 5 : 16;
        std::vector<PPC::jit::trace_segment> blocks(count);
        std::vector<PPC::jit::block_flow> flow(count);
        std::vector<std::vector<u32>> bodies(count);
        std::vector<u32> at(count + 1);
        at[0] = START_ADDRESS;
        for (u32 k = 0; k < count; ++k) {
            for (u32 n = r.below(longest) + (k ? 0 : 1); n; --n) {
                bodies[k].push_back(instruction(r, p.sf));
                if (r.chance(6)) saves(r, bodies[k]);
                if (r.chance(8)) moves(r, p.sf, bodies[k]);
            }
            at[k + 1] = at[k] + 4 * (static_cast<u32>(bodies[k].size()) + 1);
        }
        u32 exits = 0;
        const auto exit_at = [&] { return p.ends.emplace_back(EXITS + 16 * exits++); };
        std::vector<callee> callees;
        std::vector<PPC::jit::trace_segment> folded; // copies of them, one for each call
        std::vector<PPC::jit::block_flow> folded_flow;
        for (u32 k = 0; k < count; ++k) {
            const u32 here = at[k + 1] - 4;
            const bool last = k + 1 == count;
            const bool entered = flow[k].entry;
            block_flow_to(r, k, count, flow[k]);
            flow[k].entry = entered;
            const auto to = [&](i32 block) { return block >= 0 ? at[static_cast<size_t>(block)] : exit_at(); };
            u32 word;
            const u32 bi = r.chance(70) ? r.below(4) : r.below(32);
            const u32 kind = last ? 7 + r.below(3) : r.below(12);
            static constexpr u32 forms[] = {12, 4, 12, 4, 16, 16, 18, 8, 0, 10, 2};
            if (kind < 5) { // either way
                const bool back = flow[k].taken >= 0 && flow[k].taken <= static_cast<i32>(k);
                word = bc(back && r.chance(60) ? 16 : forms[r.below(11)], bi, here, to(flow[k].taken));
                flow[k].next = static_cast<i32>(k) + 1;
            } else if (kind == 5) { // on by itself: a place others come to
                word = instruction(r, p.sf);
                flow[k].taken = -1, flow[k].next = static_cast<i32>(k) + 1;
            } else if (kind == 6) { // a conditional return
                word = 0x4c000020u | forms[r.below(4)] << 21 | bi << 16;
                flow[k].taken = -1, flow[k].next = static_cast<i32>(k) + 1;
            } else if (kind == 7) { // b, forward (one back might never end)
                if (flow[k].taken >= 0 && flow[k].taken <= static_cast<i32>(k)) flow[k].taken = -1;
                word = 18u << 26 | ((to(flow[k].taken) - here) & 0x03fffffcu);
                flow[k].next = -1;
            } else if (kind == 8) {
                word = 0x4e800020u;
                flow[k].taken = flow[k].next = -1;
            } else if (kind >= 10 && at[count] < START_ADDRESS + 0xc00 && r.chance(60)) { // a call of a small function folded into the region, on from its returns
                if (callees.empty() || (callees.size() < 3 && r.chance(60))) callees.push_back(make_callee(r, p.sf, START_ADDRESS + (p.t.mappings_followed ? 0x6000 : 0xc00) + 0x140 * static_cast<u32>(callees.size())));
                const callee &f = callees[r.below(static_cast<u32>(callees.size()))];
                word = 18u << 26 | ((static_cast<u32>(f.blocks[0].ea) - here) & 0x03fffffcu) | 1;
                flow[k].taken = static_cast<i32>(count + folded.size()), flow[k].next = -1;
                for (size_t x = 0; x < f.blocks.size(); ++x) {
                    PPC::jit::block_flow g = f.flow[x];
                    const i32 base = static_cast<i32>(count + folded.size());
                    g.next = g.next < 0 ? -1 : base + g.next, g.taken = g.taken < 0 ? -1 : g.taken == RETURNS ? static_cast<i32>(k) + 1 : base + g.taken;
                    folded_flow.push_back(g);
                }
                folded.insert(folded.end(), f.blocks.begin(), f.blocks.end());
                ++folds;
            } else if (kind >= 10) { // a call, on where it returns by a way in
                word = 18u << 26 | ((p.calls.emplace_back(EXITS + 0x900 + 16 * static_cast<u32>(p.calls.size())) - here) & 0x03fffffcu) | 1;
                flow[k].taken = -1, flow[k].next = static_cast<i32>(k) + 1;
                flow[k + 1].entry = true;
            } else { // either way, both out
                word = bc(forms[r.below(4)], bi, here, exit_at());
                p.ends.push_back(here + 4);
                flow[k].taken = flow[k].next = -1;
                if (!last) p.ends.pop_back(), flow[k].next = static_cast<i32>(k) + 1;
            }
            bodies[k].push_back(word);
            blocks[k].ea = at[k], blocks[k].physical = at[k] - START_ADDRESS + 0x100000u;
            blocks[k].words = std::move(bodies[k]);
            blocks[k].io.assign(blocks[k].words.size(), false);
        }
        blocks.insert(blocks.end(), folded.begin(), folded.end()), flow.insert(flow.end(), folded_flow.begin(), folded_flow.end());
        const u32 all = static_cast<u32>(blocks.size());
        // The order they are laid out in: as they are, or the start and then any.
        std::vector<u32> order(all), place(all);
        for (u32 k = 0; k < all; ++k) order[k] = k;
        if (r.chance(50))
            for (u32 k = all - 1; k > 1; --k) std::swap(order[k], order[1 + r.below(k)]);
        for (u32 k = 0; k < all; ++k) place[order[k]] = k;
        for (u32 k = 0; k < all; ++k) {
            PPC::jit::block_flow f = flow[order[k]];
            for (i32 *to : {&f.taken, &f.next})
                if (*to >= 0) *to = static_cast<i32>(place[static_cast<size_t>(*to)]);
            f.depth = static_cast<u8>(r.below(3)), f.entry |= !k;
            p.t.segments.push_back(std::move(blocks[order[k]]));
            p.t.flow.push_back(f);
        }
        for (u32 k = 0; k < all; ++k)
            for (const i32 to : {p.t.flow[k].taken, p.t.flow[k].next})
                if (to >= 0 && to <= static_cast<i32>(k)) p.t.flow[static_cast<size_t>(to)].head = true;
        if (p.t.mappings_followed)
            for (u32 a : p.ends) p.t.far_exits.push_back({a, a});
        if (p.t.mappings_followed)
            for (u32 a : p.calls) p.t.far_exits.push_back({a, a});
        return p;
    }
    static void block_flow_to(rng &r, u32 k, u32 count, PPC::jit::block_flow &f) {
        f.taken = r.chance(80) ? static_cast<i32>(r.chance(35) ? r.below(k + 1) : k + 1 < count ? k + 1 + r.below(count - k - 1) : r.below(count)) : -1;
        f.next = -1;
    }
    // --regions-from FILE: the regions a game made (XBOX360_JIT_REGIONS_KEEP), one after another, on registers that are mostly pointers
    // and small numbers.
    std::vector<PPC::jit::trace> kept;
    bool read_kept(const char *path) {
        std::FILE *f = std::fopen(path, "rb");
        if (!f) return false;
        const auto take = [&](auto &v) { return std::fread(&v, sizeof v, 1, f) == 1; };
        std::unordered_set<u64> seen;
        for (u32 count = 0; take(count);) {
            PPC::jit::trace t;
            bool ok = true, plain = true;
            u64 hash = count;
            for (u32 i = 0; ok && i < count; ++i) {
                PPC::jit::trace_segment g;
                PPC::jit::block_flow b;
                u32 words = 0, bits = 0;
                ok = take(g.ea) && take(g.physical) && take(words);
                g.words.resize(ok ? words : 0), g.io.assign(g.words.size(), false);
                ok = ok && std::fread(g.words.data(), 4, words, f) == words && take(b.taken) && take(b.next) && take(bits) && take(b.live);
                b.depth = static_cast<u8>(bits), b.head = bits >> 8 & 1, b.entry = bits >> 16 & 1;
                for (const u32 w : g.words) {
                    hash = (hash ^ w) * 0x100000001b3ull;
                    // (The time base and the decrementer go by themselves; the MSR's changes are the machine's.)
                    const PPC::op_entry *e = PPC::decode(w);
                    const std::string_view name = e && e->name ? e->name : "";
                    const u32 spr = (w >> 16 & 31) | (w >> 6 & 0x3e0);
                    plain = plain && !name.empty() && name != "mftb" && name != "mfmsr" && !name.starts_with("mtmsr") && ((name != "mfspr" && name != "mtspr") || spr == 1 || spr == 8 || spr == 9);
                }
                t.segments.push_back(std::move(g)), t.flow.push_back(b);
            }
            if (!ok) break;
            if (plain && seen.insert(hash).second) kept.push_back(std::move(t));
        }
        std::fclose(f);
        std::printf("fuzz: %zu different regions of %s\n", kept.size(), path);
        return !kept.empty();
    }
    program make_kept(u64 seed) {
        rng r{seed};
        program p;
        p.t = kept[seed % kept.size()];
        p.real = true, p.free = r.chance(60);
        p.state = r.next();
        p.trap = r.chance(20) ? static_cast<int>(r.below(4)) : -1;
        p.rounds = p.free && r.chance(35) ? static_cast<int>(r.below(12)) : -1;
        p.counted = p.free && r.chance(25);
        if (!p.free && r.chance(60)) p.budget = r.below(400); // (spent on the way: out at a block's start)
        p.lr = EXITS + 0x800;
        p.t.mappings_followed = true;
        const auto inside = [&](u32 a) { return std::ranges::any_of(p.t.segments, [&](const auto &g) { return a - static_cast<u32>(g.ea) < 4 * g.words.size(); }); };
        for (size_t i = 0; i < p.t.segments.size(); ++i) {
            const auto &g = p.t.segments[i];
            const u32 last = static_cast<u32>(g.ea + 4 * (g.words.size() - 1)), w = g.words.back(), primary = w >> 26;
            const u32 by = primary == 18 ? static_cast<u32>(static_cast<i32>((w & 0x03fffffc) << 6) >> 6) : static_cast<u32>(static_cast<i32>(static_cast<i16>(w & 0xfffc)));
            if (primary != 18 && primary != 16) continue;
            const u32 to = (w & 2 ? 0 : last) + by;
            if (w & 1 && p.t.flow[i].next >= 0 && !inside(to)) p.calls.push_back(to);
            for (const u32 a : {to, last + 4})
                if (a >> 12 != p.t.segments[0].ea >> 12) p.t.far_exits.push_back({a, a & 0x1fffffffu});
        }
        return p;
    }
    program make(u64 seed) {
        if (!kept.empty()) return make_kept(seed);
        if (regions) return make_region(seed);
        rng r{seed};
        program p;
        p.sf = r.chance(30), p.free = r.chance(60);
        wide_reservations = r.chance(50);
        p.state = r.next();
        p.trap = r.chance(35) ? static_cast<int>(r.below(4)) : -1;
        p.rounds = p.free && r.chance(50) ? static_cast<int>(r.below(4)) : -1;
        if (!p.free && r.chance(50)) p.budget = 1 + r.below(120);
        p.counted = p.free && r.chance(50);
        p.lr = EXITS + 0x800;
        p.ends.push_back(EXITS + 0x800);
        p.t.mappings_followed = r.chance(50); // (nothing checks its pages then: they stay)
        p.page_gone = !p.t.mappings_followed && r.chance(24);
        if ((!p.free || p.counted) && r.chance(35)) p.unit_off = 1 + r.below(2);
        if (!X64) p.rounds = -1, p.counted = false, p.unit_off = 0;
        if (!TRAPS) p.trap = -1;
        if (first) p.free = true, p.rounds = -1, p.counted = false, p.budget = 1'000'000, p.unit_off = 0;
        const u32 segments = first ? 1 : 1 + r.below(5), longest = r.chance(50) ? 6 : 30;
        u32 ea = START_ADDRESS, exits = 0, placed = 1, return_to = 0;
        bool called = false;
        const auto exit_at = [&] { return p.ends.emplace_back(EXITS + 16 * exits++); };
        const auto place = [&] { return START_ADDRESS + (r.chance(20) ? 0x2000u : 0u) + 0x400u * placed++; };
        for (u32 k = 0; k < segments; ++k) {
            PPC::jit::trace_segment seg;
            seg.ea = ea, seg.physical = ea - START_ADDRESS + 0x100000u;
            for (u32 count = 1 + r.below(longest); count; --count) {
                seg.words.push_back(instruction(r, p.sf));
                if (r.chance(4)) saves(r, seg.words);
                if (r.chance(5)) moves(r, p.sf, seg.words);
            }
            const u32 at = ea + 4 * static_cast<u32>(seg.words.size());
            const auto condition = [&](bool plain) { // BO
                static constexpr u32 forms[] = {12, 4, 12, 4, 16, 18, 8, 0, 10, 2};
                return forms[r.below(plain ? 4 : 10)];
            };
            const u32 bi = r.chance(70) ? r.below(4) : r.below(32);
            if (k + 1 < segments) {
                const u32 kind = return_to ? 6 : r.below(6);
                if (kind == 6) { // the called segment's return
                    seg.words.push_back(0x4e800020u);
                    ea = return_to, return_to = 0;
                } else if (kind == 5 && k + 2 < segments) {
                    ea = place();
                    seg.words.push_back(18u << 26 | ((ea - at) & 0x03fffffcu) | 1);
                    return_to = at + 4, called = true;
                } else if (kind == 0) {
                    ea = place();
                    seg.words.push_back(18u << 26 | ((ea - at) & 0x03fffffcu));
                } else if (kind <= 2) {
                    ea = place();
                    p.ends.push_back(at + 4);
                    seg.words.push_back(bc(condition(false), bi, at, ea));
                } else {
                    seg.words.push_back(bc(condition(false), bi, at, exit_at()));
                    ea = at + 4;
                }
            } else if (!first && r.chance(55)) {
                static constexpr u32 loops[] = {16, 16, 8, 0};
                seg.words.push_back(bc(loops[r.below(4)], bi, at, START_ADDRESS));
                p.t.loops = true;
                p.ends.push_back(at + 4);
            } else {
                switch (r.below(4)) {
                    case 0: p.ends.push_back(at); break;
                    case 1: seg.words.push_back(18u << 26 | ((exit_at() - at) & 0x03fffffcu)); break;
                    case 2:
                        seg.words.push_back(bc(condition(false), bi, at, exit_at()));
                        p.ends.push_back(at + 4);
                        break;
                    default:
                        if (called) p.ends.push_back(at);
                        else {
                            seg.words.push_back(0x4e800020u);
                            // Expected back at a place: the right one, or another.
                            if (!first && r.chance(60)) p.t.return_to = r.chance(60) ? p.lr : exit_at();
                        }
                }
            }
            seg.io.assign(seg.words.size(), false);
            p.t.segments.push_back(std::move(seg));
        }
        if (first) p.t.first = &runs, p.t.first_exit = 0x55;
        // Its exits as ones the engine follows, to be linked (link_exits).
        if (p.t.mappings_followed)
            for (u32 a : p.ends) p.t.far_exits.push_back({a, a});
        return p;
    }

    static u64 integer(rng &r) {
        static constexpr u64 edges[] = {0,          1,          2,           ~0ull,       0x80000000ull, 0x7fffffffull, 0xffffffffull, 0xffffffff80000000ull,
                                        1ull << 63, 31,         32,          63,          64,            0xffull,       0x8000ull,     0xffffffffffff8000ull};
        switch (r.below(6)) {
            case 0: case 1: return edges[r.below(std::size(edges))];
            case 2: return r.below(256);
            case 3: return static_cast<u32>(r.next());
            case 4: return static_cast<u64>(static_cast<i64>(static_cast<i32>(r.next())));
            default: return r.next();
        }
    }
    static float single(rng &r) {
        switch (r.below(16)) {
            case 0: return 0.0f;
            case 1: return -0.0f;
            case 2: return std::bit_cast<float>(r.below(0x7fffff) | (r.below(2) << 31)); // a denormal
            case 3: return r.chance(30) ? std::bit_cast<float>(0x7f800000u | r.below(2) << 31) : 1.0f;
            case 4: case 5: return static_cast<float>(static_cast<i32>(r.below(200)) - 100);
            case 6: return std::bit_cast<float>(static_cast<u32>(r.next()) & 0xff7fffffu);
            default: return std::bit_cast<float>(static_cast<u32>(r.next()) & 0x807fffffu | (110 + r.below(36)) << 23);
        }
    }
    static double number(rng &r) {
        if (r.chance(50)) return single(r);
        if (r.chance(5)) return std::bit_cast<double>(r.next() & 0xffefffffffffffffull);
        return std::bit_cast<double>((r.next() & 0x800fffffffffffffull) | static_cast<u64>(1000 + r.below(48)) << 52);
    }
    void registers(const program &p, PPC::core &cpu) {
        rng r{p.state};
        for (u32 k = 0; k < 32; ++k) cpu.regs.gpr[k] = integer(r);
        for (u32 k = 0; k < 4; ++k) {
            u64 v = DATA[k] + (r.chance(60) ? 16 * r.below(64) : r.below(1024));
            if (!p.sf && k == 1) v |= r.next() << 32;
            if (!p.sf && k == 2) v = static_cast<u64>(static_cast<i64>(static_cast<i32>(v)));
            cpu.regs.gpr[POINTERS + k] = v;
        }
        for (u32 k = 0; k < 2; ++k) cpu.regs.gpr[INDICES + k] = r.chance(50) ? 16 * r.below(16) : r.below(256);
        for (u32 k = 0; k < POINTERS && p.real; ++k)
            if (k == 1 || r.chance(50)) cpu.regs.gpr[k] = DATA[r.below(4)] + 16 * r.below(64);
            else if (r.chance(60)) cpu.regs.gpr[k] = r.below(r.chance(50) ? 4 : 64);
        for (u32 k = 0; k < 32; ++k) cpu.regs.fpr[k] = std::bit_cast<u64>(number(r));
        // (No arithmetic writes these: FPSCR's last field, a rounding mode, now and then with NI.)
        for (u32 k = 28; k < 32; ++k) cpu.regs.fpr[k] = r.below(4) | (r.chance(10) ? 4 : 0);
        for (u32 k = 0; k < 128; ++k)
            for (u32 &w : cpu.regs.vr[k].w)
                switch (r.below(4)) {
                    case 0: w = static_cast<u32>(integer(r)); break;
                    case 1: w = static_cast<u32>(r.next()) & 0x1f1f1f1fu; break;
                    default: w = std::bit_cast<u32>(single(r));
                }
        for (u32 k = 0; k < 8; ++k) cpu.regs.crf[k] = static_cast<u8>(r.below(16));
        cpu.regs.xer = static_cast<u32>(r.below(8)) << 29;
        cpu.regs.lr = p.lr;
        cpu.regs.ctr = 1 + r.below(8);
        cpu.regs.vscr = 1u << 16;
        cpu.regs.fpscr = 0;
        cpu.regs.msr |= PPC::MSR_FP | PPC::MSR_VEC;
        if (p.sf) cpu.regs.msr |= 1ull << 63;
        cpu.regs.pc = p.real ? p.t.segments[0].ea : START_ADDRESS;
    }
    // A games' region's memory: pointers to the data, small numbers, floats, some zeros, wherever it looks.
    static void backdrop(u8 *to, u32 page) {
        rng r{(static_cast<u64>(page) << 20) + 0x1234567};
        for (u32 i = 0; i < 4096; i += 4) {
            const u32 kind = r.below(100);
            const u32 w = kind < 45 ? DATA[r.below(4)] + 4 * r.below(256) : kind < 70 ? r.below(64) : kind < 78 ? 0 : kind < 92 ? std::bit_cast<u32>(single(r)) : static_cast<u32>(r.next());
            for (u32 k = 0; k < 4; ++k) to[i + k] = static_cast<u8>(w >> (24 - 8 * k));
        }
    }
    template<class Put> void fill(const program &p, Put &&put) {
        rng r{p.state ^ 0x5a5a5a5aull};
        for (u32 base : DATA)
            if (!p.real)
            for (u32 a = base - 512; a < base + 2048; a += 4) {
                const u32 w = r.chance(50) ? std::bit_cast<u32>(single(r)) : static_cast<u32>(integer(r));
                for (u32 i = 0; i < 4; ++i) put(a + i, static_cast<u8>(w >> (24 - 8 * i)));
            }
        for (const auto &seg : p.t.segments)
            for (size_t k = 0; k < seg.words.size(); ++k)
                for (u32 i = 0; i < 4; ++i) put(static_cast<u32>(seg.ea + 4 * k + i), static_cast<u8>(seg.words[k] >> (24 - 8 * i)));
    }
    static bool ended(const program &p, const PPC::core &cpu) {
        if (p.real && p.ends.empty() && !cpu.stopped)
            return std::ranges::find(p.calls, static_cast<u32>(cpu.regs.pc)) == p.calls.end() &&
                   std::ranges::none_of(p.t.segments, [&](const auto &g) { return static_cast<u32>(cpu.regs.pc) - static_cast<u32>(g.ea) < 4 * g.words.size(); });
        return cpu.stopped || std::find(p.ends.begin(), p.ends.end(), static_cast<u32>(cpu.regs.pc)) != p.ends.end();
    }

    // The native run's fault at a trapped page: its site's state, the interpreter to go on from it.
    static inline PPC::jit::native_block *running{};
    static inline PPC::core *running_core{};
    static inline u8 *trapped{};
    static inline bool sites_missing{}, faulted{};
    static inline u8 *leaves{}; // a region without access: the guards' stores while the thread is asked to leave
    static constexpr u64 LEAVES = 1u << 20;
    static inline int rounds_left{};
    // A fault's registers: the general ones in their encoding's order (rax first), the XMMs, the pc, and rax to change.
    struct fault_registers {
        const u64 *gprs, *simd;
        u64 pc;
        u64 *rax;
    };
    static fuzz_step on_fault(const fault_registers &c, u64 address) {
        if (!running) return fuzz_step::none;
        const bool guard = leaves && address - reinterpret_cast<u64>(leaves) < LEAVES;
        const bool unit = unit_page && (address - reinterpret_cast<u64>(unit_page) < 4096 || address - reinterpret_cast<u64>(both_page) < 4096);
        const bool outside = address - (reinterpret_cast<u64>(window_) - WINDOW_ENDS) < WINDOW_ENDS || address - (reinterpret_cast<u64>(window_) + WINDOW_BYTES) < WINDOW_ENDS;
        if (!guard && !unit && !outside && (!trapped || address - reinterpret_cast<u64>(trapped) >= host_page())) return fuzz_step::none;
        if (guard && ((address & 4095) == 0 || rounds_left-- > 0)) { // the entry's (the run is only beginning), or a round to go
            *c.rax = 0;
            return fuzz_step::go_on;
        }
        const PPC::jit::site *at = PPC::jit::site_at(*running, c.pc);
        // (The MIR tier asks for its units once, at the entry: nothing has run, the registers and the PC are as they came.)
        if (!at && unit) return faulted = unit_faulted = true, ++units_off, fuzz_step::leave;
        if (!at) return sites_missing = true, fuzz_step::none;
        PPC::ci::restore_site(*running_core, *at, c.gprs, c.simd);
        const auto &seg = running->segments[at->segment];
        running_core->regs.pc = guard && !running->region ? running->ea : seg.ea + 4 * at->instruction; // (a back edge's: the block's start)
        if (!running->free_layout) shared().rs->budget = static_cast<i64>(c.gprs[X64 ? 3 : 15]) + (seg.n - at->instruction); // rbx, x15
        else if (counting && !guard) shared().rs->count += seg.n - at->instruction; // (as engine::native_fault; a back edge's block is not entered yet)
        faulted = true;
        if (guard) ++asked;
        if (unit) unit_faulted = true, ++units_off;
        return fuzz_step::leave;
    }
    static inline u64 asked{}, units_off{};
    u64 instructions_real{}; // run by the interpreter, of games' regions
    static inline u8 *unit_page{}, *both_page{}; // (that of code that needs both units goes with either)
    static inline bool unit_faulted{};
    // Its exits each linked to a block that writes its address as the PC, as a block entered by a link does where it leaves, and
    // stops (with room for the prologue a link enters past), or linked and cut again.
#if defined(__x86_64__)
    static void link_exits(PPC::jit::native_block &nb, bool cut, u32 pc_at) {
        static std::vector<std::unique_ptr<PPC::jit::native_block>> stops;
        const u32 pc_from = pc_at - static_cast<u32>(PPC::ci::CPU_BIAS);
        constexpr u32 ROOM = 40;
        g_jit_guards.code_writable = true;
        size_t n = 0;
        for (const auto &l : nb.links) {
            if (n == stops.size()) {
                auto stop = std::make_unique<PPC::jit::native_block>();
                u8 code[ROOM + 32];
                std::memset(code, 0x90, sizeof code);
                const u8 store[] = {0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0x49, 0x89, 0x84, 0x25}, jump[6] = {0xff, 0x25}; // mov rax, ea; mov [r13 + pc], rax; jmp [rip]
                const u64 to = reinterpret_cast<u64>(PPC::jit::ret_stub());
                std::memcpy(code + ROOM, store, sizeof store), std::memcpy(code + ROOM + 14, &pc_from, 4);
                std::memcpy(code + ROOM + 18, jump, 6), std::memcpy(code + ROOM + 24, &to, 8);
                stop->free_layout = stop->guarded = stop->mir = stop->x64 = true;
                if (!PPC::jit::place_code(*stop, code, sizeof code)) return;
                stops.push_back(std::move(stop));
            }
            PPC::jit::native_block &stop = *stops[n++];
            stop.ea = l.ea, stop.keyed = nb.keyed;
            std::memcpy(stop.code + ROOM + 2, &stop.ea, 8);
            linked += PPC::jit::link(nb, l.offset, stop);
            if (cut) PPC::jit::unlink(nb, l.offset);
        }
    }
#else
    static void link_exits(PPC::jit::native_block &nb, bool cut, u32 pc_at) {
        static std::vector<std::unique_ptr<PPC::jit::native_block>> stops;
        constexpr u32 ROOM = 10; // (instructions)
        g_jit_guards.code_writable = true;
        write_mode(true);
        size_t n = 0;
        for (const auto &l : nb.links) {
            if (n == stops.size()) {
                auto stop = std::make_unique<PPC::jit::native_block>();
                const u64 to = reinterpret_cast<u64>(PPC::jit::ret_stub());
                u32 code[ROOM + 8];
                for (u32 k = 0; k < ROOM; ++k) code[k] = 0xd503201fu;
                code[ROOM] = 0x58000000u | 4 << 5 | 16; // ldr x16, ea; str x16, [x20, pc]; ldr x17, to; br x17
                code[ROOM + 1] = 0xf9000000u | (pc_at / 8) << 10 | 20 << 5 | 16;
                code[ROOM + 2] = 0x58000000u | 4 << 5 | 17;
                code[ROOM + 3] = 0xd61f0000u | 17 << 5;
                std::memcpy(code + ROOM + 6, &to, 8);
                stop->free_layout = stop->guarded = true;
                if (!PPC::jit::place_code(*stop, code, sizeof code)) return write_mode(false);
                write_mode(true);
                stops.push_back(std::move(stop));
            }
            PPC::jit::native_block &stop = *stops[n++];
            stop.ea = l.ea, stop.keyed = nb.keyed;
            std::memcpy(stop.code + 4 * (ROOM + 4), &stop.ea, 8);
            linked += PPC::jit::link(nb, l.offset, stop);
            if (cut) PPC::jit::unlink(nb, l.offset);
        }
        write_mode(false);
    }
#endif
    static inline u64 linked{}, misaligned{}, conditionals{}, returns_in{};
    // Whether an instruction is one of a unit's, as the tier's guards have it.
    static bool of_unit(u32 op, u32 unit) {
        const PPC::op_entry *e = PPC::decode(op);
        if (!e || !e->name) return false;
        const std::string_view name = e->name;
        const u32 primary = op >> 26;
        if (unit == PPC::jit::G_VEC) return primary == 4 || primary == 5 || primary == 6 || (primary == 31 && (name.starts_with("lv") || name.starts_with("stv")));
        return primary == 59 || primary == 63 || name.starts_with("lf") || name.starts_with("stf");
    }
    static inline bool counting{};

    // A loop that never ends: a second on, its guard's address made a wild one (the fault is then the program's failure).
    static inline std::atomic<u64> entries{};
    static inline u64 *volatile leave_word{};
    [[noreturn]] static void watch() {
        for (u64 last = 0;; std::this_thread::sleep_for(std::chrono::seconds(1))) {
            const u64 at = entries;
            if (in_native && at == last && leave_word) *leave_word = 1ull << 46;
            last = at;
        }
    }
    // The vector registers a caller expects kept (Windows), from before enter(): where it leaves by a fault, LLVM's landing after
    // __builtin_setjmp puts them back from 128 bytes off their places in its frame.
    struct kept_vectors {
#if defined(_WIN32) && defined(__x86_64__)
        alignas(16) u8 held[160];
        kept_vectors() {
            asm volatile("movaps %%xmm6, 0(%0); movaps %%xmm7, 16(%0); movaps %%xmm8, 32(%0); movaps %%xmm9, 48(%0); movaps %%xmm10, 64(%0);"
                         "movaps %%xmm11, 80(%0); movaps %%xmm12, 96(%0); movaps %%xmm13, 112(%0); movaps %%xmm14, 128(%0); movaps %%xmm15, 144(%0)"
                         :: "r"(held) : "memory");
        }
        void put_back() const {
            asm volatile("movaps 0(%0), %%xmm6; movaps 16(%0), %%xmm7; movaps 32(%0), %%xmm8; movaps 48(%0), %%xmm9; movaps 64(%0), %%xmm10;"
                         "movaps 80(%0), %%xmm11; movaps 96(%0), %%xmm12; movaps 112(%0), %%xmm13; movaps 128(%0), %%xmm14; movaps 144(%0), %%xmm15"
                         :: "r"(held) : "memory", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
        }
#else
        void put_back() const {}
#endif
    };
    // Into native code; false where it left by a fault. (By itself: the landing keeps none of its caller's registers.)
    [[gnu::noinline]] static bool enter(PPC::core &cpu, PPC::jit::native_block &nb) {
#if defined(_WIN32)
        if (__builtin_setjmp(native_jump)) return false;
#else
        if (sigsetjmp(native_jump, 1)) return false;
#endif
        env &e = shared();
        leave_word = reinterpret_cast<u64 *>(reinterpret_cast<u8 *>(&cpu) + e.L.leave);
        ++entries;
        in_native = 1;
        typedef void (*entry_fn)(PPC_CI_ORDER(PPC::ci::cpu_at, const PPC::ci::cell *, PPC::ci::run_state *, u8 *), PPC::ci::handler) PPC_CI_CC;
        reinterpret_cast<entry_fn>(PPC::jit::entry_stub())(PPC_CI_ORDER(&cpu, nullptr, e.rs, e.aperture), reinterpret_cast<PPC::ci::handler>(nb.code));
        in_native = 0;
        return true;
    }

    // Empty where the two runs agree.
    std::string run(program p, bool &nan, u64 *ran = nullptr) {
        env &e = shared();
        nan = false;
        // Some first code made before the machine turned the stores' wake on, and asked for its fault sites after.
        struct wake_option {
            std::atomic<u32> *const mask = PPC::store_wake_mask;
            void set(bool on) const { PPC::store_wake_mask = on ? mask : nullptr; }
            ~wake_option() { set(true); }
        } const option;
        const bool off = first && p.state % 3 == 0;
        option.set(!off);
        test_memory ref_memory;
        PPC::core ref;
        registers(p, ref);
        if (p.real) ref_memory.backdrop = &backdrop;
        fill(p, [&](u32 a, u8 v) { ref_memory.at(a) = v; });
        ref.mem = {&ref_memory, test_memory::read, test_memory::write, test_memory::fetch};
        u64 ref_steps = 0, unit_at = ~0ull; // (the instructions before the first of the unit that is off)
        wakes = wake_mix = 0;
        const auto is_nan = [](u32 w) { return (w & 0x7fffffffu) > 0x7f800000u; };
        for (u32 calls = 0; !ended(p, ref) && ref_steps < 20000;) {
            if (returned(p, ref)) {
                if (++calls > 5000) break;
                continue;
            }
            // (A NaN arithmetic made, not one that was in a register or in memory: the programs' vectors are full of those.)
            const PPC::op_entry *op = nullptr;
            u32 word = 0;
            for (u32 i = 0; i < 4; ++i) word = word << 8 | ref_memory.at(static_cast<u32>(ref.regs.pc) + i);
            if (!nan) op = PPC::decode(word);
            if (p.unit_off && unit_at == ~0ull && of_unit(word, p.unit_off)) unit_at = ref_steps;
            // (A store-conditional across its operand's alignment is nothing a program may do: the chip interrupts there, and
            // AArch64's compare-and-swap faults.)
            if (const u32 extended = word >> 1 & 0x3ff; !X64 && word >> 26 == 31 && (word & 1) && (extended == 150 || extended == 214)) {
                const u32 ra = word >> 16 & 31, rb = word >> 11 & 31;
                if (((ra ? ref.regs.gpr[ra] : 0) + ref.regs.gpr[rb]) & (extended == 214 ? 7 : 3)) return ++misaligned, std::string();
                ++conditionals;
            }
            const std::string_view name = op ? op->name : "";
            const bool arithmetic = name.starts_with("f") || (name.starts_with("v") && name.find("fp") != std::string_view::npos);
            ref_steps += ref.run(1);
            if (!arithmetic) continue;
            const u32 rd = word >> 21 & 31, wide = rd | (word >> 2 & 3) << 5; // (VMX128's register, seven bits)
            if (name[0] == 'f') nan = std::isnan(std::bit_cast<double>(ref.regs.fpr[rd]));
            else
                for (u32 k : {rd, wide})
                    for (u32 w : ref.regs.vr[k].w) nan = nan || is_nan(w);
        }
        const u64 ref_wakes = std::exchange(wakes, 0), ref_mix = std::exchange(wake_mix, 0);
        if (ref.stopped || ref_steps >= 20000 || !ended(p, ref)) return ++given_up, std::string();
        if (p.real) p.ends.push_back(static_cast<u32>(ref.regs.pc)), instructions_real += ref_steps;
        write_mode(true);
        PPC::jit::block_count = p.counted;
        auto nb = compile(p);
        PPC::jit::block_count = false;
        write_mode(false);
        if (!nb) return ++declined, std::string();
        if (ran) *ran += nb->n;
        if (p.free && p.state % 4) link_exits(*nb, p.state % 4 == 1, e.L.pc);

        u8 *window = window_;
        window_memory memory{window};
        PPC::core got;
        registers(p, got);
        // (The pages the interpreter touched; native code that looks at another finds zeros there.)
        for (const auto &[page, bytes] : ref_memory.pages)
            if (p.real) backdrop(window + (static_cast<u64>(page) << 12), page);
        fill(p, [&](u32 a, u8 v) { window[a] = v; });
        got.mem = {&memory, window_memory::read, window_memory::write, window_memory::fetch};
        struct alignas(16) record { const void *cells; const void *entry; u64 p[2]; };
        std::vector<std::unique_ptr<record>> records;
        const auto slot = [&](u32 pc, u64 tag) {
            records.push_back(std::make_unique<record>(record{nullptr, PPC::jit::ret_stub(), {tag, 0}}));
            *reinterpret_cast<u64 *>(e.aperture + (static_cast<u64>(pc) << 1)) = reinterpret_cast<u64>(&records.back()->p);
        };
        for (u32 a : p.ends) slot(a, 0);
        for (u32 a : p.calls) slot(a, 0);
        for (const auto &seg : p.t.segments)
            for (u32 k = 0; k <= seg.words.size(); ++k) {
                const bool gone = p.page_gone && static_cast<u32>(seg.ea) >> 12 == (START_ADDRESS >> 12) + 2;
                slot(static_cast<u32>(seg.ea) + 4 * k, PPC::jit::code_tag(seg.physical + 4 * k + (gone ? 0x10'0000 : 0), p.sf));
            }
        e.rs->window = window, e.rs->aperture = e.aperture;
        enter_window(window);
        e.rs->count = 0, e.rs->budget = p.budget, e.rs->exit = PPC::ci::exit_kind::none;
        trapped = nullptr, faulted = sites_missing = false;
        if (p.trap >= 0) {
            trapped = window + (static_cast<u32>(got.regs.gpr[POINTERS + p.trap]) & ~static_cast<u32>(host_page() - 1));
            page_access(trapped, false);
        }
        unit_faulted = false;
        if (p.unit_off) {
            unit_page = reinterpret_cast<u8 *>(e.rs) + 4096 * (1 + p.unit_off);
            both_page = reinterpret_cast<u8 *>(e.rs) + 4096 * (1 + PPC::jit::G_FP_VEC);
            page_access(unit_page, false), page_access(both_page, false);
        }
        running = nb.get(), running_core = &got, counting = p.counted;
        if (p.rounds >= 0) {
            rounds_left = p.rounds;
            *reinterpret_cast<u64 *>(reinterpret_cast<u8 *>(&got) + e.L.leave) = reinterpret_cast<u64>(leaves) + LEAVES / 2 - reinterpret_cast<u64>(e.rs);
        }
        const host_rounding rounding(0);
#if defined(__x86_64__)
        // (As engine::enter leaves it: native code changes the host's rounding with FPSCR[RN], and its thread's record.)
        auto &thread = PPC::ci::engine::thread_state();
        thread.rounding = 0, thread.fpcr = _mm_getcsr(), e.rs->thread = &thread;
#else
        auto &thread = PPC::ci::engine::thread_state();
        thread.rounding = 0, thread.fpcr = rounding.saved, e.rs->thread = &thread;
#endif
        std::string problem;
        option.set(true);
        const kept_vectors vectors;
        bool came_out = enter(got, *nb);
        // (Back from a call by the region's way in there.)
        while (came_out && returned(p, got)) {
            const auto way = std::ranges::find_if(nb->ways_in, [&](const auto &x) { return x->ea == static_cast<u32>(got.regs.pc); });
            if (way == nb->ways_in.end()) break;
            ++returns_in;
            e.rs->exit = PPC::ci::exit_kind::none;
            came_out = enter(got, **way);
        }
        vectors.put_back();
        option.set(!off);
        if (!came_out && !faulted) {
            char text[160];
            std::snprintf(text, sizeof text, "    native code faulted at +%#llx%s\n",
                          static_cast<unsigned long long>(fault_pc - reinterpret_cast<u64>(nb->code)), sites_missing ? " (no site there)" : "");
            problem = text;
        }
        rounding.restore();
        running = nullptr;
        if (unit_page) page_access(unit_page, true), page_access(both_page, true), unit_page = nullptr;
        if (trapped) page_access(trapped, true), trapped = nullptr;
        if (faulted) ++faults;
        *reinterpret_cast<u64 *>(reinterpret_cast<u8 *>(&got) + e.L.leave) = 0;
        if (!problem.empty()) return munmap(window_ - WINDOW_ENDS, WINDOW_BYTES + 2 * WINDOW_ENDS), make_window(), problem;
        u64 got_steps = static_cast<u64>(p.counted ? -e.rs->count : p.budget - e.rs->budget);
        const u64 native_steps = got_steps;
        for (u32 k = 0; !ended(p, got) && k < 26000; ++k) // (the interpreter's 20,000 and the 5,000 calls it may come back from)
            if (!returned(p, got)) got_steps += got.run(1);
        if ((!nb->free_layout || p.counted) && got_steps != ref_steps) {
            char text[120];
            std::snprintf(text, sizeof text, "    steps  interpreter %llu native %llu%s\n", static_cast<unsigned long long>(ref_steps),
                          static_cast<unsigned long long>(got_steps), faulted ? " (faulted)" : "");
            problem = text;
        }
        if (p.unit_off && !unit_faulted && native_steps > unit_at) {
            char text[140];
            std::snprintf(text, sizeof text, "    a unit that is off used without its guard: fault, instruction %llu of %llu run natively\n", static_cast<unsigned long long>(unit_at),
                          static_cast<unsigned long long>(native_steps));
            problem += text;
        }
        // (Which NaN an operation of two gives is the compiler's choice of operand order: any NaN is as good.)
        for (u32 k = 0; k < 32; ++k)
            if (std::isnan(std::bit_cast<double>(ref.regs.fpr[k])) && std::isnan(std::bit_cast<double>(got.regs.fpr[k]))) got.regs.fpr[k] = ref.regs.fpr[k];
        for (u32 k = 0; k < 128; ++k)
            for (u32 i = 0; i < 4; ++i)
                if (is_nan(ref.regs.vr[k].w[i]) && is_nan(got.regs.vr[k].w[i])) got.regs.vr[k].w[i] = ref.regs.vr[k].w[i];
        if (wakes != ref_wakes || wake_mix != ref_mix) {
            char text[120];
            std::snprintf(text, sizeof text, "    wakes  interpreter %llu native %llu%s\n", static_cast<unsigned long long>(ref_wakes),
                          static_cast<unsigned long long>(wakes), wakes == ref_wakes ? " (another address)" : "");
            problem += text;
        }
        if (ref.regs.pc != got.regs.pc) {
            char text[120];
            std::snprintf(text, sizeof text, "    pc     interpreter %llx native %llx\n", static_cast<unsigned long long>(ref.regs.pc),
                          static_cast<unsigned long long>(got.regs.pc));
            problem += text;
        }
        problem += compare(ref, ref_memory, got, window);
        // The window's pages zero again for the next.
        for (const auto &[page, bytes] : ref_memory.pages) page_zero(window + (static_cast<u64>(page) << 12));
        if (!problem.empty()) {
            munmap(window_ - WINDOW_ENDS, WINDOW_BYTES + 2 * WINDOW_ENDS);
            make_window();
        }
        return problem;
    }
    // The window, with a stretch at either end that no access reaches, as the machine's has: an address below 0 or past 4 GB, which
    // wraps, leaves native code at its site.
    static constexpr u64 WINDOW_ENDS = 1u << 20;
    static inline u8 *window_{};
    static void make_window() {
        window_ = static_cast<u8 *>(map_zeroed(WINDOW_BYTES + 2 * WINDOW_ENDS)) + WINDOW_ENDS;
#if !defined(_WIN32)
        mprotect(window_ - WINDOW_ENDS, WINDOW_ENDS, PROT_NONE), mprotect(window_ + WINDOW_BYTES, WINDOW_ENDS, PROT_NONE);
#endif
    }

    // A page's access off (a trap) and on again; a page's bytes zero again; a region no access reaches.
#if defined(_WIN32)
    static void page_access(void *at, bool on) {
        DWORD old = 0;
        VirtualProtect(at, 4096, on ? PAGE_READWRITE : PAGE_NOACCESS, &old);
    }
    static void page_zero(void *at) { VirtualFree(at, 4096, MEM_DECOMMIT); }
    static u8 *no_access(u64 bytes) { return static_cast<u8 *>(VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS)); }
#else
    static void page_access(void *at, bool on) { mprotect(at, host_page(), on ? PROT_READ | PROT_WRITE : PROT_NONE); }
#if defined(__linux__)
    static void page_zero(void *at) { madvise(reinterpret_cast<void *>(reinterpret_cast<u64>(at) & ~(host_page() - 1)), host_page(), MADV_DONTNEED); }
#else
    static void page_zero(void *at) { // (macOS's MADV_DONTNEED keeps the bytes: the page made anew)
        mmap(reinterpret_cast<void *>(reinterpret_cast<u64>(at) & ~(host_page() - 1)), host_page(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0);
    }
#endif
    static u8 *no_access(u64 bytes) {
        void *p = mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        return p == reinterpret_cast<void *>(-1) ? nullptr : static_cast<u8 *>(p);
    }
#endif

    // The wake a store-conditional that stored calls (PPC::store_wake), here one that leaves nothing in any register a C
    // call may change, and keeps what it was called with.
    static inline std::atomic<u32> parked{1};
    static inline u64 wakes{}, wake_mix{};
    [[gnu::noinline]] static void wake(void *, u64 ea) {
        ++wakes, wake_mix = wake_mix * 31 + ea;
#if defined(__aarch64__)
        __asm__ volatile("mov x0, #0x5555555555555555; mov x1, x0; mov x2, x0; mov x3, x0; mov x4, x0; mov x5, x0; mov x6, x0; mov x7, x0; mov x8, x0; "
                         "mov x9, x0; mov x10, x0; mov x11, x0; mov x12, x0; mov x13, x0; mov x14, x0; mov x15, x0; mov x16, x0; mov x17, x0" ::: "x0", "x1", "x2",
                         "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "cc");
        __asm__ volatile("movi v0.16b, #0x5a; movi v1.16b, #0x5a; movi v2.16b, #0x5a; movi v3.16b, #0x5a; movi v4.16b, #0x5a; movi v5.16b, #0x5a; "
                         "movi v6.16b, #0x5a; movi v7.16b, #0x5a; movi v16.16b, #0x5a; movi v17.16b, #0x5a; movi v18.16b, #0x5a; movi v19.16b, #0x5a; "
                         "movi v20.16b, #0x5a; movi v21.16b, #0x5a; movi v22.16b, #0x5a; movi v23.16b, #0x5a; movi v24.16b, #0x5a; movi v25.16b, #0x5a; "
                         "movi v26.16b, #0x5a; movi v27.16b, #0x5a; movi v28.16b, #0x5a; movi v29.16b, #0x5a; movi v30.16b, #0x5a; movi v31.16b, #0x5a" ::: "v0",
                         "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28",
                         "v29", "v30", "v31");
#else
        __asm__ volatile("movabs $0x5a5a5a5a5a5a5a5a, %%rax; mov %%rax, %%rcx; mov %%rax, %%rdx; mov %%rax, %%r8; mov %%rax, %%r9; "
                         "mov %%rax, %%r10; mov %%rax, %%r11; movq %%rax, %%xmm0; punpcklqdq %%xmm0, %%xmm0; movaps %%xmm0, %%xmm1; "
                         "movaps %%xmm0, %%xmm2; movaps %%xmm0, %%xmm3; movaps %%xmm0, %%xmm4; movaps %%xmm0, %%xmm5" ::: "rax", "rcx", "rdx", "r8",
                         "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "cc");
#if !defined(_WIN32)
        // And what System V lets a C function change besides (compiled code keeps guest registers there: its entry into C
        // keeps them).
        __asm__ volatile("movabs $0xa5a5a5a5a5a5a5a5, %%rax; mov %%rax, %%rsi; mov %%rax, %%rdi; movq %%rax, %%xmm6; punpcklqdq %%xmm6, %%xmm6; "
                         "movaps %%xmm6, %%xmm7; movaps %%xmm6, %%xmm8; movaps %%xmm6, %%xmm9; movaps %%xmm6, %%xmm10; movaps %%xmm6, %%xmm11; "
                         "movaps %%xmm6, %%xmm12; movaps %%xmm6, %%xmm13; movaps %%xmm6, %%xmm14; movaps %%xmm6, %%xmm15" ::: "rax", "rsi", "rdi",
                         "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc");
#endif
#endif
    }

    int go(u64 count, u64 seed) {
        PPC::store_wake_mask = &parked, PPC::store_wake = &wake;
        if (!shared().ready) return std::printf("fuzz: the JIT could not be set up in this process\n"), 1;
        PPC::jit::cycle_tally = false;
        make_window();
        leaves = no_access(LEAVES);
        catch_native_faults();
        make_pool();
        if (X64) std::thread(&watch).detach();
        u32 printed = 0;
        for (u64 i = 0; i < count; ++i) {
            program p = make(seed + i);
            bool nan = false;
            ++programs;
            std::string problem = run(p, nan, &instructions);
            if (problem.empty()) continue;
            if (nan && !nans && problem.find("fault") == std::string::npos) {
                ++by_nan;
                continue;
            }
            ++differ;
            if (printed++ >= 12) continue;
            // Smaller: each instruction (not the branches) out where it still differs without it.
            for (bool less = true; less;) {
                less = false;
                for (auto &seg : p.t.segments)
                    for (u32 &w : seg.words) {
                        const u32 primary = w >> 26;
                        if (w == NOP || primary == 16 || primary == 18 || (primary == 19 && w == 0x4e800020u)) continue;
                        const u32 was = std::exchange(w, NOP);
                        bool ignored = false;
                        if (const std::string still = run(p, ignored); !still.empty() && (!ignored || nans || still.find("fault") != std::string::npos)) problem = still, less = true;
                        else w = was;
                    }
            }
            bool ignored = false;
            run(p, ignored); // (its code the last one XBOX360_JIT_X64_DUMP_AT prints)
            if (p.real) std::printf("(the region at %08llx)\n", static_cast<unsigned long long>(p.t.segments[0].ea));
            std::printf("DIFFERS  --fuzz 1 --seed %llu  (%s, %s%s%s)\n%s", static_cast<unsigned long long>(seed + i), p.sf ? "64-bit" : "32-bit",
                        p.free ? "free running" : "fixed clock", p.t.loops ? ", loops" : "", p.trap >= 0 ? ", a page trapped" : "", problem.c_str());
            for (const auto &seg : p.t.segments)
                for (size_t k = 0; k < seg.words.size(); ++k) {
                    if (seg.words[k] == NOP) continue;
                    char text[96];
                    PPC::disassemble(seg.words[k], seg.ea + 4 * k, text, sizeof text);
                    std::printf("      %08llx  %08x  %s\n", static_cast<unsigned long long>(seg.ea + 4 * k), seg.words[k], text);
                }
            std::fflush(stdout);
        }
        std::printf("fuzz: %llu programs from seed %llu: %llu differ (%llu more where arithmetic made a NaN), %llu faulted (%llu asked to leave), %llu declined, %llu the interpreter stopped at, %llu native instructions\n",
                    static_cast<unsigned long long>(programs), static_cast<unsigned long long>(seed), static_cast<unsigned long long>(differ),
                    static_cast<unsigned long long>(by_nan), static_cast<unsigned long long>(faults), static_cast<unsigned long long>(asked), static_cast<unsigned long long>(declined),
                    static_cast<unsigned long long>(given_up),
                    static_cast<unsigned long long>(instructions));
        if (X64)
            std::printf("fuzz: %llu left at the guard of a unit that is off, %llu exits linked, %llu calls' returns by a region's way in, %llu calls folded in\n",
                        static_cast<unsigned long long>(units_off), static_cast<unsigned long long>(linked), static_cast<unsigned long long>(returns_in), static_cast<unsigned long long>(folds));
        else
            std::printf("fuzz: %llu not compared for a misaligned store-conditional, %llu store-conditionals run, %llu exits linked\n",
                        static_cast<unsigned long long>(misaligned), static_cast<unsigned long long>(conditionals), static_cast<unsigned long long>(linked));
        if (!kept.empty()) std::printf("fuzz: %llu instructions of games' regions run by the interpreter\n", static_cast<unsigned long long>(instructions_real));
        return differ ? 1 : 0;
    }
};
#if defined(_WIN32)
fuzz_step fuzz_fault(EXCEPTION_POINTERS *e, u64 address) {
    CONTEXT &c = *e->ContextRecord;
    return fuzzer::on_fault({&c.Rax, reinterpret_cast<const u64 *>(&c.FltSave.XmmRegisters[0]), c.Rip, &c.Rax}, address);
}
#elif defined(__aarch64__)
fuzz_step fuzz_fault(ucontext_t *uc, u64 address) {
#if defined(__APPLE__)
    const auto &g = uc->uc_mcontext->__ss;
    u64 gprs[31], unused = 0;
    for (u32 k = 0; k < 29; ++k) gprs[k] = g.__x[k];
    gprs[29] = g.__fp, gprs[30] = g.__lr;
    u64 simd[64]; // the low halves, then the high ones (the engine's restore_vectors)
    for (u32 k = 0; k < 32; ++k) simd[k] = static_cast<u64>(uc->uc_mcontext->__ns.__v[k]), simd[32 + k] = static_cast<u64>(uc->uc_mcontext->__ns.__v[k] >> 64);
    return fuzzer::on_fault({gprs, simd, g.__pc, &unused}, address);
#else
    (void)uc, (void)address;
    return fuzz_step::none;
#endif
}
#else
fuzz_step fuzz_fault(ucontext_t *uc, u64 address) {
    greg_t *g = uc->uc_mcontext.gregs;
    const u64 gprs[16] = {static_cast<u64>(g[REG_RAX]), static_cast<u64>(g[REG_RCX]), static_cast<u64>(g[REG_RDX]), static_cast<u64>(g[REG_RBX]),
                          static_cast<u64>(g[REG_RSP]), static_cast<u64>(g[REG_RBP]), static_cast<u64>(g[REG_RSI]), static_cast<u64>(g[REG_RDI]),
                          static_cast<u64>(g[REG_R8]),  static_cast<u64>(g[REG_R9]),  static_cast<u64>(g[REG_R10]), static_cast<u64>(g[REG_R11]),
                          static_cast<u64>(g[REG_R12]), static_cast<u64>(g[REG_R13]), static_cast<u64>(g[REG_R14]), static_cast<u64>(g[REG_R15])};
    return fuzzer::on_fault({gprs, reinterpret_cast<const u64 *>(uc->uc_mcontext.fpregs->_xmm), static_cast<u64>(g[REG_RIP]),
                             reinterpret_cast<u64 *>(&g[REG_RAX])},
                            address);
}
#endif
