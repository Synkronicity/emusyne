// XBOX360_EXIT_CENSUS=1: every 16th exit to the interpreter's address, in a ring of the last 64K
// (any thread's; a lost race costs a sample).
namespace {
constexpr size_t EXIT_RING = 1u << 16;
std::array<std::atomic<u64>, EXIT_RING> exit_ring{};
std::atomic<u64> exit_count{};
} // namespace

// The instruction word at each address sampled (the census's), last seen; 0 where it did not translate as RAM.
std::array<std::atomic<u64>, EXIT_RING> exit_words{};
// The whole run's exits by instruction (one in 16, as the ring), the census's other table.
static std::atomic<u64> g_exits_by_op[1024];
static std::atomic<const char *> g_exit_op_names[1024];
void engine::note_exit(u64 pc, u32 word) {
    const u64 n = exit_count.fetch_add(1, std::memory_order_relaxed);
    if (n & 15) return;
    if (const op_entry *e = word ? decode(word) : nullptr) {
        const unsigned id = static_cast<unsigned>(e->id) & 1023;
        g_exits_by_op[id].fetch_add(1, std::memory_order_relaxed);
        g_exit_op_names[id].store(e->name, std::memory_order_relaxed);
    } else g_exits_by_op[1023].fetch_add(1, std::memory_order_relaxed);
    exit_ring[(n >> 4) & (EXIT_RING - 1)].store(pc | 1, std::memory_order_relaxed);
    exit_words[(n >> 4) & (EXIT_RING - 1)].store(u64{word} | u64{static_cast<u32>(pc)} << 32, std::memory_order_relaxed);
}

// The CI's mode and ee exits by instruction (their words: rfid, sc, mtmsr...; 0: native code's own), all of them.
static std::atomic<u64> g_mode_exits[64];
static std::atomic<u32> g_mode_exit_words[64];
void engine::note_mode_exit(u32 word) {
    const u32 op = word & 0xfc0007ff; // the primary and extended opcodes
    for (u32 i = 0; i < 64; ++i) {
        u32 have = g_mode_exit_words[i].load(std::memory_order_relaxed);
        if (!have && !g_mode_exits[i].load(std::memory_order_relaxed) && g_mode_exit_words[i].compare_exchange_strong(have, op)) have = op;
        if (have != op) continue;
        g_mode_exits[i].fetch_add(1, std::memory_order_relaxed);
        return;
    }
}

void engine::dump_native_map(const char *path) {
    if (jobs_told()) write_jobs();
    FILE *f = std::fopen(path, "w");
    if (!f) {
        std::fprintf(stderr, "[ppc ci] could not write the native map %s\n", path);
        return;
    }
    // XBOX360_JIT_MAP_CODE=ea[,ea...]: those blocks' code too, as path.EA.bin; =all: every block's, one after another in
    // the map's order, as path.code.bin.
    const char *code_of = test_env("XBOX360_JIT_MAP_CODE");
    const std::lock_guard held(lock);
    FILE *all = nullptr;
    if (code_of && !std::strcmp(code_of, "all")) all = std::fopen((std::string(path) + ".code.bin").c_str(), "wb");
    // XBOX360_JIT_MAP_SEGMENTS=1: every block's segments (address, place in RAM, instructions) as path.segments, to count copies.
    FILE *segments = test_env("XBOX360_JIT_MAP_SEGMENTS") ? std::fopen((std::string(path) + ".segments").c_str(), "w") : nullptr;
    for (const auto &[code, nb] : by_code) {
        if (all) std::fwrite(nb->code, 1, nb->code_bytes, all);
        if (segments)
            for (const auto &g : nb->segments) std::fprintf(segments, "%llx %llx %x %u\n", static_cast<unsigned long long>(code), static_cast<unsigned long long>(g.ea), g.physical, g.n);
        std::fprintf(f, "%llx %x %llx %x %u\n", static_cast<unsigned long long>(code), nb->code_bytes,
                     static_cast<unsigned long long>(nb->ea), nb->physical, nb->n);
        char ea[24];
        std::snprintf(ea, sizeof ea, "%llx", static_cast<unsigned long long>(nb->ea));
        if (code_of && std::strstr(code_of, ea)) {
            char name[600];
            std::snprintf(name, sizeof name, "%s.%s.bin", path, ea);
            if (FILE *b = std::fopen(name, "wb")) {
                std::fwrite(nb->code, 1, nb->code_bytes, b);
                std::fclose(b);
            }
        }
    }
    std::fclose(f);
    if (all) std::fclose(all);
    if (segments) std::fclose(segments);
    std::fprintf(stderr, "[ppc ci] %zu native blocks mapped to %s\n", by_code.size(), path);
}

// The PCs chains ended at, a kind at a time: one in 8, up to 64K places a kind.
static std::mutex g_places_lock;
static std::unordered_map<u64, u64> g_places[32]; // (16 on: those that went on in place)
void engine::note_place(exit_kind kind, u64 pc, u64 from, bool in_place) {
    static std::atomic<u32> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) & 7) return;
    const std::lock_guard held(g_places_lock);
    auto &m = g_places[(static_cast<u8>(kind) & 15) + (in_place ? 16 : 0)];
    if (m.size() < 65536) ++m[kind == exit_kind::mode || kind == exit_kind::ee ? from : pc];
}
static void print_places() {
    static const char *const names[16] = {"none", "miss", "budget", "interp", "pc64", "stale", "hot", "guard", "ee", "event", "mode", "yield"};
    const std::lock_guard held(g_places_lock);
    for (u32 way = 0; way < 24; ++way) {
        const u32 k = way % 12;
        u64 all = 0;
        std::vector<std::pair<u64, u64>> top;
        for (const auto &[pc, count] : g_places[k + (way < 12 ? 0 : 16)]) top.emplace_back(count, pc), all += count;
        if (!all) continue;
        std::sort(top.rbegin(), top.rend());
        std::fprintf(stderr, "[ppc ci] %s, %s (%zu places):", names[k], way >= 12 ? "in place, on at" : k == 8 || k == 10 ? "chains entered at" : "at", top.size());
        for (size_t i = 0; i < top.size() && i < 14; ++i)
            std::fprintf(stderr, " %llx %.1f%%", static_cast<unsigned long long>(top[i].second), 100.0 * static_cast<double>(top[i].first) / static_cast<double>(all));
        std::fprintf(stderr, "\n");
    }
}

void engine::print_exit_census() const {
    print_places();
    std::fprintf(stderr, "[ppc ci] mode and ee exits, by instruction:");
    for (u32 i = 0; i < 64; ++i)
        if (const u64 n = g_mode_exits[i].load(std::memory_order_relaxed)) {
            const u32 word = g_mode_exit_words[i].load(std::memory_order_relaxed);
            const op_entry *e = word ? decode(word) : nullptr;
            std::fprintf(stderr, " %s %llu", !word ? "native" : e ? e->name : "?", static_cast<unsigned long long>(n));
        }
    std::fprintf(stderr, "\n");
    {
        std::vector<std::pair<u64, unsigned>> ops;
        u64 all = 0;
        for (unsigned i = 0; i < 1024; ++i)
            if (const u64 v = g_exits_by_op[i].load(std::memory_order_relaxed)) ops.emplace_back(v, i), all += v;
        std::sort(ops.begin(), ops.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        std::fprintf(stderr, "[ppc ci] exits to the interpreter over the run, by instruction (one in 16 sampled, %llu):", static_cast<unsigned long long>(all));
        for (size_t i = 0; i < ops.size() && i < 24; ++i) {
            const char *name = ops[i].second == 1023 ? "(word unread)" : g_exit_op_names[ops[i].second].load();
            std::fprintf(stderr, "%s %s %.1f%%", i % 8 ? "" : "\n  ", name ? name : "?", 100.0 * static_cast<double>(ops[i].first) / static_cast<double>(std::max<u64>(all, 1)));
        }
        std::fprintf(stderr, "\n");
    }
    std::unordered_map<u64, u64> by_pc;
    u64 total = 0;
    for (const auto &e : exit_ring)
        if (const u64 v = e.load(std::memory_order_relaxed)) ++by_pc[v & ~1ull], ++total;
    std::vector<std::pair<u64, u64>> top(by_pc.begin(), by_pc.end());
    std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    std::fprintf(stderr, "[ppc ci] exits to the interpreter by address (XBOX360_EXIT_CENSUS, %llu samples of the last):",
                 static_cast<unsigned long long>(total));
    for (size_t i = 0; i < top.size() && i < 40; ++i)
        std::fprintf(stderr, "%s %08llx %.1f%%", i % 8 ? "" : "\n  ", static_cast<unsigned long long>(top[i].first), 100.0 * top[i].second / std::max<u64>(1, total));
    std::fprintf(stderr, "\n");
    // The top ones' instructions (their words, and the decoder's names).
    std::fprintf(stderr, "[ppc ci]   their instructions:");
    for (size_t i = 0; i < top.size() && i < 16; ++i)
        for (const auto &w : exit_words)
            if (const u64 v = w.load(std::memory_order_relaxed); (v >> 32) == static_cast<u32>(top[i].first)) {
                const u32 word = static_cast<u32>(v);
                const op_entry *e = word ? decode(word) : nullptr;
                std::fprintf(stderr, "%s %08llx %08x %s", i % 4 ? ";" : "\n  ", static_cast<unsigned long long>(top[i].first), word, e ? e->name : "?");
                break;
            }
    std::fprintf(stderr, "\n");
}
