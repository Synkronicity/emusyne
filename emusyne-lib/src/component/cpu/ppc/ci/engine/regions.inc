// XBOX360_JIT_REGIONS=1[,instructions,blocks,after_calls,callee_instructions]: the limits of the regions made.
static const jit::region::limits &region_limits() {
    static const jit::region::limits most = [] {
        jit::region::limits l;
        u32 after_calls = 1;
        l.callee_instructions = 24;
        if (const char *v = test_env("XBOX360_JIT_REGIONS")) std::sscanf(v, "%*u,%u,%u,%u,%u", &l.instructions, &l.blocks, &after_calls, &l.callee_instructions);
        l.after_calls = after_calls;
        return l;
    }();
    return most;
}

u64 engine::function_start(core &c, u64 ea) {
    const u8 *const ram = m.ram(m.opaque);
    u64 page = ~0ull;
    u32 physical = 0;
    const auto word = [&](u64 at, u32 &op) {
        if (at >> 12 != page) {
            page = at >> 12;
            if (!m.code_page(m.opaque, c, at & ~0xfffull, physical)) return page = ~0ull, false;
        }
        op = load_be32(ram + (physical | static_cast<u32>(at & 0xfff)));
        return true;
    };
    constexpr u32 FAR = 1024, MFLR_R12 = 0x7d8802a6u; // (as functions that call begin; between two there may be a word of zeros)
    u32 op = 0;
    for (u64 at = ea, end = ea - 4ull * FAR; at > end && at > 4; at -= 4) {
        if (called.contains(static_cast<u32>(at)) || (word(at, op) && op == MFLR_R12)) return at;
        if (!word(at - 4, op) || !op) return at;
    }
    return ea;
}

jit::region::found engine::look_region(core &c, const block &b, u64 enter) {
    const u8 *ram = m.ram(m.opaque);
    if (!ram || b.keyed || b.sf) return {};
    const auto block_at = [&](u64 ea, u32 physical) -> const block * {
        const auto it = blocks.find((static_cast<u64>(static_cast<u32>(ea)) << 32) | physical);
        return it == blocks.end() ? nullptr : it->second.get();
    };
    u64 page = ~0ull;
    u32 page_physical = 0;
    bool page_there = false;
    const auto translate = [&](u64 ea, u32 &physical) {
        if (ea >> 12 != page) {
            page = ea >> 12, page_there = m.code_page(m.opaque, c, ea & ~0xfffull, page_physical);
            if (page_there) note_built(page_physical >> 12), note_traced(page_physical >> 12); // before its words are read
        }
        physical = page_physical | static_cast<u32>(ea & 0xfff);
        return page_there;
    };
    // (A device's access, and what is the CI's, end it.)
    const auto read = [&](u64 ea, u32 &op, u32 &physical) {
        if (ea >> 32 || (ea != b.ea && charged(ea)) || !translate(ea, physical)) return false;
        op = load_be32(ram + physical);
        return !(io_page(physical) && io_instructions.contains(physical) && io_capable(op));
    };
    const auto ran = [&](u64 ea) -> u64 {
        u32 physical{};
        if (ea >> 32 || !translate(ea, physical)) return 0;
        const block *const x = block_at(ea, physical);
        if (!x) return 0;
        if (!free_layouts()) return x->native || x->native_tried ? static_cast<u64>(HOT) + 2 : x->cells ? static_cast<u64>(x->cells[0].p.entry.unused) + 1 : 0;
        if (!x->native) return 0;
        return x->native->first && !x->wanted ? static_cast<u64>(std::max(first_runs - x->runs, 0)) + 1 : static_cast<u64>(first_runs) + 1;
    };
    jit::region::found f = jit::region::look(b.ea, region_limits(), read, [&](u64 ea) { return called.contains(static_cast<u32>(ea)); }, ran);
    // Where it has a loop, or ways that meet; one way through is a trace's, which follows calls too.
    if (!f.joined) return {};
    if (enter != ~0ull) {
        const auto at = std::ranges::find(f.places, enter, &jit::region::code::place::ea);
        if (at == f.places.end()) return {};
        at->entry = true;
    }
    return f;
}

jit::trace engine::make_region(const jit::region::found &f, const jit::trace &t, u32 *left_out) {
    const jit::region::unit u = jit::region::build(f, region_limits());
    if (left_out) *left_out = u.left_out;
    bool loop = false, meets = false;
    std::vector<u8> ways(u.blocks.size());
    for (const auto &x : u.blocks) {
        loop |= x.head;
        for (const i32 to : {x.next, x.taken})
            if (to >= 0) meets |= ++ways[static_cast<size_t>(to)] > 1;
    }
    if (u.blocks.size() < 2 || (!loop && !meets) || (t.loops && !loop)) return {};
    // XBOX360_JIT_REGIONS_AT=from,to (hex; a test switch): those that start there alone, each told.
    static const std::pair<u64, u64> only = [] {
        const char *v = test_env("XBOX360_JIT_REGIONS_AT");
        char *end = nullptr;
        const u64 from = v ? std::strtoull(v, &end, 16) : 0;
        return std::pair<u64, u64>{from, end && *end == ',' ? std::strtoull(end + 1, nullptr, 16) : ~0ull};
    }();
    if (f.start < only.first || f.start >= only.second) return {};
    if (only.second != ~0ull) std::fprintf(stderr, "[ppc-jit] region %08llx: %zu blocks, %u instructions\n", static_cast<unsigned long long>(f.start), u.blocks.size(), u.instructions);
    jit::trace r = jit::region::as_trace(u);
    for (auto &seg : r.segments) seg.io.assign(seg.words.size(), false);
    // XBOX360_JIT_REGIONS_KEEP=file (a test): each region as the compiler gets it, for ppc-xenia-tests --regions-from.
    static std::FILE *const keep = test_env("XBOX360_JIT_REGIONS_KEEP") ? std::fopen(test_env("XBOX360_JIT_REGIONS_KEEP"), "wb") : nullptr;
    if (keep) {
        static std::mutex one;
        const std::lock_guard held(one);
        const auto put = [&](const auto &v) { std::fwrite(&v, sizeof v, 1, keep); };
        put(static_cast<u32>(r.segments.size()));
        for (size_t i = 0; i < r.segments.size(); ++i) {
            const auto &g = r.segments[i];
            const auto &x = r.flow[i];
            put(g.ea), put(g.physical), put(static_cast<u32>(g.words.size()));
            std::fwrite(g.words.data(), 4, g.words.size(), keep);
            put(x.taken), put(x.next), put(static_cast<u32>(x.depth | x.head << 8 | x.entry << 16)), put(x.live);
        }
        std::fflush(keep);
    }
    return r;
}
