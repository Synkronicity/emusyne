bool x64_tier() {
    static const bool on = [] {
        const char *v = test_env("XBOX360_JIT_X64");
        if (v && *v == '0') return false;
        return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2") &&
               __builtin_cpu_supports("movbe") && __builtin_cpu_supports("lzcnt") && __builtin_cpu_supports("f16c");
    }();
    return on;
}

namespace {
// What this tier made, for XBOX360_JIT_X64_REPORT at the end of a run.
struct tallies {
    std::atomic<u64> blocks{}, instructions{}, bytes{}, ticks{}, unsettled{}, called{};
    // By op_id, 0 a word the decoder has no entry for.
    std::array<std::atomic<u32>, static_cast<size_t>(op_id::count)> ends{}, handlers{};
    ~tallies() {
        if (!test_env("XBOX360_JIT_X64_REPORT")) return;
        const u64 n = instructions.load();
        std::fprintf(stderr, "[ppc-x64] made %llu blocks, %llu instructions in %llu bytes (%.1f each) in %.1f ms; %llu given up on\n",
                     static_cast<unsigned long long>(blocks.load()), static_cast<unsigned long long>(n), static_cast<unsigned long long>(bytes.load()),
                     n ? static_cast<double>(bytes.load()) / static_cast<double>(n) : 0.0, 1e3 * static_cast<double>(ticks.load()) / static_cast<double>(std::max<u64>(emu_rdtsc_hz(), 1)),
                     static_cast<unsigned long long>(unsettled.load()));
        const auto list = [](const char *title, const std::array<std::atomic<u32>, static_cast<size_t>(op_id::count)> &m) {
            std::vector<std::pair<u32, size_t>> v;
            for (size_t id = 0; id < m.size(); ++id)
                if (m[id]) v.push_back({m[id], id});
            std::sort(v.rbegin(), v.rend());
            std::fprintf(stderr, "[ppc-x64] %s:", title);
            for (size_t i = 0; i < v.size() && i < 30; ++i) std::fprintf(stderr, " %s %u", v[i].second ? op_id_names[v[i].second] : "(unknown)", v[i].first);
            std::fprintf(stderr, "\n");
        };
        list("stopped before", ends);
        list("the interpreter's by a call", handlers);
    }
};
tallies g_made;
void tally(std::array<std::atomic<u32>, static_cast<size_t>(op_id::count)> tallies::*list, u32 op) {
    const op_entry *e = decode(op);
    (g_made.*list)[e ? static_cast<size_t>(e->id) : 0].fetch_add(1, std::memory_order_relaxed);
}
} // namespace

static const layout *first_layout = nullptr; // (the engine's, one for all)
void first_sites(native_block &b) {
    const std::unique_ptr<u32[]> from = std::move(b.source);
    trace t;
    i32 runs = 0;
    t.first = &runs, t.sites_into = &b.sites, t.wakes = from[0] >> 31;
    const u32 count = from[0] & 0x7fffffff;
    trace_segment &g = t.segments.emplace_back();
    g.ea = b.ea, g.physical = b.physical;
    g.words.assign(&from[1], &from[1] + count);
    for (u32 i = 0; i < count; ++i) g.io.push_back(from[1 + count + i / 32] >> (i & 31) & 1);
    u32 bytes = 0;
    compile_trace_x64(*first_layout, t, b.sf, &bytes, true);
    if (bytes != b.code_bytes) {
        std::fprintf(stderr, "[ppc-x64] the block at %08llx, made again for its fault sites, is %u bytes and not %u\n",
                     static_cast<unsigned long long>(b.ea), bytes, b.code_bytes);
        std::abort();
    }
}

void unpack_sites(native_block &b) {
    packed_sites::unpack(b.packed.get(), b.packed.get() + b.packed_bytes, b.sites);
    b.packed.reset();
}

std::unique_ptr<native_block> compile_trace_x64(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout) {
    struct timed {
        const u64 start = emu_rdtsc();
        ~timed() { g_made.ticks.fetch_add(emu_rdtsc() - start, std::memory_order_relaxed); }
    } const timing;
    if (!L.ready || L.census || !L.rs_spill || (cycle_tally && free_layout) || t.segments.empty() || t.segments[0].words.empty() || !ret_stub()) return nullptr;
    // XBOX360_JIT_X64_KEEP=a,b: only this tier's compiles a to b - 1, the rest MIR's (bisecting, with XBOX360_JIT_SYNC=1).
    static std::atomic<u32> serial{0};
    static const std::pair<u32, u32> keep = [] {
        const char *v = test_env("XBOX360_JIT_X64_KEEP");
        if (!v || !*v) return std::pair<u32, u32>{0, ~0u};
        char *end = nullptr;
        const u32 from = static_cast<u32>(std::strtoul(v, &end, 0));
        return std::pair<u32, u32>{from, end && *end == ',' ? static_cast<u32>(std::strtoul(end + 1, nullptr, 0)) : from + 1};
    }();
    const u32 id = serial.fetch_add(1, std::memory_order_relaxed);
    if (id < keep.first || id >= keep.second) return nullptr;

    // XBOX360_JIT_X64_LEAVE=name:lo-hi (hex): the traces that start in lo to hi with an instruction of that name in them left
    // to MIR, each printed (to bisect by where the code is).
    struct leave_range { std::string name; u64 lo{}, hi{}; };
    static const leave_range leave = [] {
        leave_range r;
        const char *v = test_env("XBOX360_JIT_X64_LEAVE"), *colon = v ? std::strchr(v, ':') : nullptr;
        if (!colon) return r;
        r.name.assign(v, colon);
        char *end = nullptr;
        r.lo = std::strtoull(colon + 1, &end, 16);
        if (*end == '-') r.hi = std::strtoull(end + 1, nullptr, 16);
        return r;
    }();
    if (!leave.name.empty())
        for (const auto &sg : t.segments)
            for (u32 w : sg.words) {
                const op_entry *e = decode(w);
                if (!e || !e->name || leave.name != e->name) continue;
                const u64 at = t.segments[0].ea & 0xffffffffull;
                const bool left = at >= leave.lo && at < leave.hi;
                std::fprintf(stderr, "[ppc-x64-leave] %08llx %s%s\n", static_cast<unsigned long long>(at), left ? "MIR" : "here", t.loops ? " loops" : "");
                if (left) return nullptr;
                goto kept;
            }
kept:

    // A region: its blocks in one page or followed as the MMU changes, its flow within it.
    if (!t.flow.empty()) {
        if (t.keyed || t.loops || t.first || t.flow.size() != t.segments.size()) return nullptr;
        for (size_t i = 0; i < t.flow.size(); ++i) {
            if (t.segments[i].words.empty() || (!t.mappings_followed && t.segments[i].ea >> 12 != t.segments[0].ea >> 12)) return nullptr;
            for (const i32 to : {t.flow[i].taken, t.flow[i].next})
                if (to >= static_cast<i32>(t.flow.size())) return nullptr;
        }
    }
    tier c(L, t, sf, free_layout);
    // Where native code ends, each segment's count and where each key is used.
    c.guarded = free_layout || !g_jit_guards.kick_budget;
    tier::result r{};
    if (t.first) {
        // In one pass: the registers' next uses not known (the one used longest ago goes), a guard before the first instruction of
        // either unit, its exits through the aperture: most of these blocks run a few times, and a link costs more to make.
        if (!free_layout) return nullptr;
        c.final = c.unit_guards = true;
        r = c.run();
        if (t.sites_into) {
            packed_sites::unpack(c.sites.data(), c.sites.data() + c.sites.size(), *t.sites_into), *ends_at_op = c.a.pos();
            return nullptr;
        }
        if (r == tier::result::end_before && c.ended_at) tally(&tallies::ends, c.ended_at);
        if (!c.n) return nullptr;
    } else {
        c.waits = t.flow.empty() && trace_waits_only(t);
        if (c.run() == tier::result::end_before && c.ended_at) tally(&tallies::ends, c.ended_at);
        if (!c.n) {
            if (ends_at_op) *ends_at_op = c.ended_at;
            return nullptr;
        }
        c.length = c.n;
        for (const auto &sg : c.segs) c.counts.push_back(sg.n);
        c.fp_used = c.uses_fp, c.vec_used = c.uses_vec;
        // XBOX360_JIT_X64_UNIT_GUARDS=0: one guard at the trace's entry for the units it uses, as before 2026-12-22.
        static const bool entry_only = test_env("XBOX360_JIT_X64_UNIT_GUARDS") && test_env("XBOX360_JIT_X64_UNIT_GUARDS")[0] == '0';
        c.unit_guards = !entry_only && (c.fp_used || c.vec_used);
        if (!c.unit_guards) {
            c.guarded = c.guarded || c.fp_used || c.vec_used;
            c.page = c.fp_used ? (c.vec_used ? G_FP_VEC : G_FP) : (c.vec_used ? G_VEC : G_EVENT);
        }
        c.sort_uses();
        c.final = true;
        static const bool no_links = test_env("XBOX360_JIT_NO_LINKS") != nullptr;
        c.linking = can_link() && !no_links && !cycle_tally;
        // A loop's repeating round apart from its first, where it is not too long to have twice.
        constexpr u32 PEEL_MAX = 300;
        c.peel = c.went_back && c.length <= PEEL_MAX;
        for (size_t i = 0; i < t.flow.size(); ++i) // (next_use: a region's loops go round to their first uses)
            c.went_back |= (t.flow[i].taken >= 0 && t.flow[i].taken <= static_cast<i32>(i)) || (t.flow[i].next >= 0 && t.flow[i].next <= static_cast<i32>(i));
        for (u32 tries = 0; tries < 8; ++tries) {
            c.weaken_all = tries >= 5;
            r = c.run();
            if (!c.again) break;
        }
    }
    if (c.unit_guards && !c.region && ((c.uses_fp && !c.fp_on) || (c.uses_vec && !c.vec_on && !c.vec_moves))) {
        std::fprintf(stderr, "[ppc-x64] the trace at %08llx uses a unit no guard names: left to the cached interpreter\n",
                     static_cast<unsigned long long>(t.segments[0].ea));
        return nullptr;
    }
    if (c.again || c.a.too_far) {
        g_made.unsettled.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }

    auto made = std::make_unique<native_block>();
    native_block &b = *made;
    b.keyed = t.keyed;
    b.first = t.first != nullptr;
    b.ea = t.segments[0].ea;
    b.physical = t.segments[0].physical;
    b.sf = sf;
    b.n = c.n;
    b.segments = std::move(c.segs);
    b.page = c.page, b.guard_bytes = c.guard_bytes;
    b.guarded = c.guarded;
    b.free_layout = free_layout;
    b.mir = b.x64 = true;
    b.region = c.region;
    if (!c.sites.empty()) {
        b.packed_bytes = static_cast<u32>(c.sites.size());
        b.packed = std::make_unique_for_overwrite<u8[]>(c.sites.size());
        std::memcpy(b.packed.get(), c.sites.data(), c.sites.size());
    }
    if (t.first) {
        const trace_segment &g = t.segments[0];
        const u32 count = static_cast<u32>(g.words.size());
        b.source = std::make_unique<u32[]>(1 + count + (count + 31) / 32);
        b.source[0] = count | (c.wakes ? 1u << 31 : 0);
        std::memcpy(&b.source[1], g.words.data(), 4 * count);
        for (u32 i = 0; i < count; ++i)
            if (g.io[i]) b.source[1 + count + i / 32] |= 1u << (i & 31);
        first_layout = &L;
        b.spent = static_cast<u32>(c.w.spent.at);
    }
    b.links = std::move(c.links);
    // XBOX360_JIT_X64_DUMP_AT=address,address (hex): the code of the traces starting there, as bytes.
    static const std::vector<u64> dump_at = [] {
        std::vector<u64> out;
        const char *v = test_env("XBOX360_JIT_X64_DUMP_AT");
        for (char *end = nullptr; v && *v; v = *end == ',' ? end + 1 : nullptr) {
            out.push_back(std::strtoull(v, &end, 16));
            if (end == v) break;
        }
        return out;
    }();
    if (std::find(dump_at.begin(), dump_at.end(), b.ea & 0xffffffffull) != dump_at.end()) {
        std::string text;
        char hex[4];
        for (u8 v : c.a.b) std::snprintf(hex, sizeof hex, "%02x", v), text += hex;
        std::fprintf(stderr, "[ppc-x64] %#llx: %u instructions, %zu bytes, %u of its fault sites%s; segments", static_cast<unsigned long long>(b.ea), b.n, c.a.b.size(),
                     b.packed_bytes, t.loops ? ", loops" : "");
        for (const auto &sg : b.segments) std::fprintf(stderr, " %llx+%u", static_cast<unsigned long long>(sg.ea), sg.n);
        std::fprintf(stderr, "\n");
        for (size_t k = 0; k < b.segments.size() && k < t.segments.size(); ++k)
            for (u32 i = 0; i < b.segments[k].n && i < t.segments[k].words.size(); ++i) {
                char line[96];
                disassemble(t.segments[k].words[i], t.segments[k].ea + 4ull * i, line, sizeof line);
                std::fprintf(stderr, "[ppc-x64-guest] %08llx %08x %s%s\n", static_cast<unsigned long long>(t.segments[k].ea + 4ull * i),
                             t.segments[k].words[i], line, t.segments[k].io[i] ? " (device)" : "");
            }
        std::fprintf(stderr, "[ppc-x64-code] %s\n", text.c_str());
    }
    if (!place_code(b, c.a.b.data(), c.a.b.size())) return nullptr;
    for (const auto &[block, offset] : c.ways_in) {
        auto way = std::make_unique<native_block>();
        way->ea = t.segments[block].ea, way->physical = t.segments[block].physical, way->sf = sf;
        way->n = b.segments[block].n, way->segments = b.segments; // (all of it: gone where any of it is written)
        way->page = b.page, way->guard_bytes = b.guard_bytes, way->guarded = b.guarded, way->free_layout = b.free_layout, way->mir = way->x64 = way->region = true;
        way->code = b.code + offset;
        g_jit_guards.code_writable ? put_before_code(*way, b.code + offset - BEFORE_CODE) : way.reset();
        if (way) b.ways_in.push_back(std::move(way));
    }
    for (const auto &l : b.links)
        if (l.offset & native_block::link::NOTE) unlink(b, l.offset); // (by_table_stub's place from here)
    if (ends_at_op) *ends_at_op = r == tier::result::end_before ? c.ended_at : 0;
    for (u32 op : c.handled) tally(&tallies::handlers, op);
    g_made.blocks.fetch_add(1, std::memory_order_relaxed);
    g_made.instructions.fetch_add(b.n, std::memory_order_relaxed);
    g_made.bytes.fetch_add(b.code_bytes, std::memory_order_relaxed);
    return made;
}
