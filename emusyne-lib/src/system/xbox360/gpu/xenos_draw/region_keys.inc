namespace {

namespace {
// A region's key in the index (`run`, cleared past its limit: texture_index's run or buffer_run):
// its bytes hashed with `seed`, or its last hash kept where the RAM write log saw no store to it since. `seed` must tell regions at one address
// apart (a texture's layout, a buffer's length). The log's session for this run of the ring is
// opened by the first. `kept` and `hashed` count which; `what` names the region where
// XBOX360_VERIFY_WRITE_LOG=1 (every kept key hashed anyway) finds a write the log missed.
// One region's key (kept_region_key's), its session already open.
u64 kept_one_key(texture_index &idx, texture_index::seen_table &run, const u8 *ram,
                 u64 ram_size, u32 at, u32 n, u64 seed, const char *what, u64 &kept, u64 &hashed, u64 *stamp_of = nullptr,
                 const std::vector<byte_range> *only = nullptr) {
    // Its bytes' hash: `only` those, put together, where it is given.
    const auto bytes_hash = [&]() -> u64 {
        if (!only) return XXH3_64bits_withSeed(ram + at, n, seed);
        alignas(64) static thread_local u8 together[TEXEL_MAP_LIMIT];
        size_t have = 0;
        for (const byte_range &p : *only) std::memcpy(together + have, ram + at + p.at, p.bytes), have += p.bytes;
        return XXH3_64bits_withSeed(together, have, seed);
    };
    auto &log = jsm::g_ram_write_log;
    const bool logged = log.in_session();
    const u64 where = seed ^ (u64{at} * 0x9E3779B97F4A7C15ull);
    const texture_index::seen_key *seen = run.find(where);
    bool reuse = seen && (!logged || log.unwritten(ram + at, n, seen->stamp));
    static const bool verify = test_env("XBOX360_VERIFY_WRITE_LOG") != nullptr;
    // With the check, each region's bytes as hashed kept beside its key: a miss shows what changed.
    static std::unordered_map<u64, std::vector<u8>> verify_bytes;
    // A mismatch whose pages show a store or note now (the log no longer vouches for them) is a store that came
    // after the log was asked, landing while the check hashed: as the GPU reading before it, not a miss.
    if (reuse && logged && verify && bytes_hash() != seen->key &&
        (std::atomic_thread_fence(std::memory_order_acquire), !log.unwritten(ram + at, n, seen->stamp))) {
        static std::atomic<u64> raced{0};
        const u64 k = raced.fetch_add(1, std::memory_order_relaxed) + 1;
        if ((k & (k - 1)) == 0) std::fprintf(stderr, "[xenos draw] the write log's check raced a store (%llu so far): not a miss\n", static_cast<unsigned long long>(k));
        reuse = false;
    }
    if (reuse && logged && verify && bytes_hash() != seen->key) {
        ++idx.log_missed;
        std::fprintf(stderr, "[xenos draw] the RAM write log missed a write: %s at %08x (%u bytes); hashed at stamp %llu, the log now at %llu\n",
                     what, at, n, static_cast<unsigned long long>(seen->stamp), static_cast<unsigned long long>(log.stamp()));
        if (const auto old = verify_bytes.find(where); old != verify_bytes.end() && old->second.size() == n) {
            // The bytes that changed: how many, their 128-byte lines, the first few words before and after.
            u32 changed = 0, lines = 0, first = n, last = 0, shown = 0;
            for (u32 i = 0; i < n; i += 128) {
                bool line = false;
                for (u32 j = i; j < std::min(n, i + 128); ++j)
                    if (old->second[j] != ram[at + j]) {
                        ++changed, line = true, first = std::min(first, j), last = j;
                    }
                lines += line;
            }
            std::fprintf(stderr, "[xenos draw]   %u bytes changed in %u 128-byte lines, +%x to +%x;", changed, lines, first, last);
            for (u32 j = first & ~3u; j + 4 <= n && shown < 8; j += 4) {
                u32 a, b;
                std::memcpy(&a, old->second.data() + j, 4);
                std::memcpy(&b, ram + at + j, 4);
                if (a != b) {
                    std::fprintf(stderr, " +%x %08x->%08x", j, __builtin_bswap32(a), __builtin_bswap32(b));
                    ++shown;
                }
            }
            std::fprintf(stderr, "\n");
        }
        // The layer's view of each of its pages.
        for (u32 p = at & ~4095u; p < at + n; p += 4096) {
            char audit[256];
            PPC::host_mmu::write_log_audit(p, audit, sizeof audit);
            const auto h = log.history(ram + p);
            std::fprintf(stderr, "[xenos draw]   %s; mark %llu, noted %llu, folded %llu (session %u of %u), armed %llu, stored %llu\n", audit,
                         static_cast<unsigned long long>(h.mark), static_cast<unsigned long long>(h.noted), static_cast<unsigned long long>(h.folded),
                         h.fold_session, h.session, static_cast<unsigned long long>(h.armed), static_cast<unsigned long long>(h.stored));
        }
        reuse = false;
    }
    if (reuse) {
        ++kept;
        if (stamp_of) *stamp_of = logged ? seen->stamp : 0;
        return seen->key;
    }
    // Watched before it is read: a store while it is hashed makes the next read hash again.
    const u64 stamp = logged ? coherence::source_check::log_watch(ram, ram_size, at, n) : 0;
    // XBOX360_HASH_CENSUS=1: the bytes hashed and the time, by what, and the regions hashed most,
    // printed each 4 GB hashed.
    static const bool hash_census = test_env("XBOX360_HASH_CENSUS") != nullptr;
    u64 h0 = 0;
    if (hash_census) h0 = emu_rdtsc();
    const u64 k = bytes_hash();
    if (hash_census) {
        u64 h1, hz;
        h1 = emu_rdtsc();
        hz = emu_rdtsc_hz();
        static std::map<std::string, std::array<u64, 3>> by_what; // hashes, bytes, ticks
        static std::map<std::pair<u32, u32>, u64> places;
        static u64 total = 0;
        // Why hashed: never seen here (or the run cleared), or why the write log did not vouch for it.
        static const char *const why_names[] = {" (trusted?)", " (no session)", " (cooling)", " (unwatched)", " (unarmed)", " (stored)", " (marked)"};
        const int why = !seen ? -1 : log.untrusted_why(ram + at, n, seen->stamp);
        auto &w = by_what[std::string(what) + (why < 0 ? " (new)" : why_names[why])];
        // The pages a store was caught on, each counted once a hash.
        static std::map<u32, u64> stored_pages;
        if (why == 5)
            for (u32 page = at & ~4095u; page < at + n; page += 4096)
                if (log.untrusted_why(ram + page, 1, seen->stamp) == 5) ++stored_pages[page];
        ++w[0], w[1] += n, w[2] += h1 - h0;
        ++places[{at, n}];
        if ((total += n) >= (u64{4} << 30)) {
            std::fprintf(stderr, "[xenos hash] the last 4 GB hashed:");
            for (const auto &[name, v] : by_what)
                std::fprintf(stderr, " %s %llu (%.0f MB, %.0f ms);", name.c_str(), static_cast<unsigned long long>(v[0]), v[1] / 1048576.0,
                             1000.0 * v[2] / hz);
            std::vector<std::pair<u64, std::pair<u32, u32>>> top;
            for (const auto &[place, times] : places) top.push_back({times * place.second, place});
            std::sort(top.rbegin(), top.rend());
            const auto ls = log.stats();
            std::fprintf(stderr, "\n[xenos hash]   the write log: %llu sessions, %llu pages folded, %llu cooled (%llu for armings that bought nothing), %llu watched, "
                                 "%llu armings before a session's end",
                         static_cast<unsigned long long>(ls.sessions), static_cast<unsigned long long>(ls.folded),
                         static_cast<unsigned long long>(ls.cooled), static_cast<unsigned long long>(ls.cooled_idle), static_cast<unsigned long long>(ls.watched_pages),
                         static_cast<unsigned long long>(ls.armed_early));
            std::vector<std::pair<u64, u32>> sp;
            for (const auto &[page, times] : stored_pages) sp.push_back({times, page});
            std::sort(sp.rbegin(), sp.rend());
            std::fprintf(stderr, "\n[xenos hash]   %zu pages stored on; the most:", sp.size());
            for (size_t i = 0; i < sp.size() && i < 12; ++i)
                std::fprintf(stderr, " %08x x%llu;", sp[i].second, static_cast<unsigned long long>(sp[i].first));
            stored_pages.clear();
            std::fprintf(stderr, "\n[xenos hash]   the most:");
            for (size_t i = 0; i < top.size() && i < 8; ++i)
                std::fprintf(stderr, " %08x+%x x%llu;", top[i].second.first, top[i].second.second,
                             static_cast<unsigned long long>(top[i].first / top[i].second.second));
            std::fprintf(stderr, "\n");
            by_what.clear();
            places.clear();
            total = 0;
        }
    }
    ++hashed, idx.ranges_hashed += only != nullptr;
    run.put(where, {k, stamp});
    if (stamp_of) *stamp_of = stamp;
    if (verify) verify_bytes[where].assign(ram + at, ram + at + n);
    return k;
}
} // namespace

// A decode of `bytes` the renderer will keep under `key`: held, the least recently used let go past the index's limit.
static void hold_decoded(texture_index &idx, u64 key, u64 bytes) { idx.hold(key, bytes); }

// XBOX360_RECENT_KEYS=0, or the write log checked at each use: no region's key kept past the question.
static bool recent_keys_off() {
    static const bool off = (test_env("XBOX360_RECENT_KEYS") && test_env("XBOX360_RECENT_KEYS")[0] == '0') || test_env("XBOX360_VERIFY_WRITE_LOG");
    return off;
}

// A region's name in texture_index::recent, and the two records that may hold it.
static u64 region_name(u32 at, u32 n, u64 seed) { return (seed ^ (u64{at} * 0x9E3779B97F4A7C15ull)) + n; }

static texture_index::recent_key *region_set(texture_index &idx, u64 where) {
    return &idx.recent[2 * ((where * 0xD6E8FEB86659FD93ull) >> (64 - texture_index::RECENT_SETS_LOG2))];
}

// Those records asked of memory, for a question that comes later in the draw's capture (each had been waited for in its turn,
// 7% of the command processor's time in Red Dead Redemption's town).
static void region_ahead(texture_index &idx, u32 at, u32 n, u64 seed) {
    if (!idx.recent.empty()) __builtin_prefetch(region_set(idx, region_name(at, n, seed)));
}

static u64 region_key_of(texture_index &idx, texture_index::seen_table &run, const u8 *ram,
                         u64 ram_size, u32 at, u32 n, u64 seed, const char *what, u64 &kept, u64 &hashed,
                         texture_index::recent_key **region, const std::vector<byte_range> *only) {
    struct timed {
        texture_index &idx;
        u64 from;
        ~timed() {
            if constexpr (CAPTURE_TIMES) idx.key_ticks += emu_rdtsc() - from;
        }
    } timing{idx, CAPTURE_TIMES ? emu_rdtsc() : 0};
    ++idx.key_calls;
    idx.key_chunks += (n + 65535) / 65536;
    auto &log = jsm::g_ram_write_log;
    if (log.active() && !idx.session_open) {
        log.begin_session();
        idx.session_open = true;
    }
    // A large region keyed by its 64 KB chunks, each kept or hashed on its own (the region's key the
    // hash of theirs): a store to one page hashes that chunk again, not the region. Civilization
    // Revolution's map textures (2-8 MB), a page of each written every run of the ring, had been
    // hashed whole at each draw that read them: 30 GB a second, three quarters of the command
    // processor's time, ~5 pictures a second.
    constexpr u32 CHUNK = 64 * 1024;
    // Vouched for since the log last changed there: as it was.
    const bool recent_off = recent_keys_off();
    const u64 where = region_name(at, n, seed);
    const bool lasting = !recent_off && log.in_session();
    const u64 changes = lasting ? log.changes(ram + at, n) : 0;
    if (lasting && idx.recent.empty()) idx.recent.resize(size_t{2} << texture_index::RECENT_SETS_LOG2);
    texture_index::recent_key *const set = lasting ? region_set(idx, where) : nullptr;
    if (set)
        for (auto *r = set; r < set + 2; ++r) {
            if (r->where != where || r->bytes != n || r->forgotten != idx.forgotten) continue;
            // (`changes` was read before the question, as an answer kept with it needs.)
            if (r->changes != changes && !(r->stamp && log.unwritten(ram + at, n, r->stamp))) break;
            r->changes = changes;
            ++kept, ++idx.key_recent;
            if (region) *region = r;
            return r->key;
        }
    // `vouched`: the log said so just now; else (hashed just now) its pages are asked about at the next read.
    const auto remember = [&](u64 key, u64 stamp, bool vouched) {
        if (!set) return key;
        auto *r = set[1].where == where && set[1].bytes == n ? set + 1 : set;
        if (r == set && !(set[0].where == where && set[0].bytes == n)) set[1] = set[0], set[0].held = nullptr;
        r->where = where, r->changes = vouched ? changes : ~u64{0}, r->key = key, r->stamp = stamp, r->bytes = n, r->forgotten = idx.forgotten;
        if (region) *region = r;
        return key;
    };
    static_assert(TEXEL_MAP_LIMIT <= 2 * CHUNK);
    if (n <= 2 * CHUNK) {
        u64 stamp = 0;
        const u64 before = hashed, key = kept_one_key(idx, run, ram, ram_size, at, n, seed, what, kept, hashed, &stamp, only);
        return remember(key, stamp, hashed == before);
    }
    const u32 count = (n + CHUNK - 1) / CHUNK;
    u64 chunk_keys[256];
    std::vector<u64> more;
    u64 *keys = chunk_keys;
    if (count > 256) {
        more.resize(count);
        keys = more.data();
    }
    u64 chunks_kept = 0, chunks_hashed = 0;
    for (u32 i = 0; i < count; ++i) {
        const u32 off = i * CHUNK;
        keys[i] = kept_one_key(idx, run, ram, ram_size, at + off, std::min(CHUNK, n - off), seed ^ (u64{n} << 32) ^ 0x43484E4Bull,
                               what, chunks_kept, chunks_hashed);
    }
    ++(chunks_hashed ? hashed : kept);
    const u64 key = XXH3_64bits_withSeed(keys, sizeof(u64) * count, seed);
    return chunks_hashed ? key : remember(key, 0, true);
}

u64 kept_region_key(texture_index &idx, texture_index::seen_table &run, const u8 *ram,
                    u64 ram_size, u32 at, u32 n, u64 seed, const char *what, u64 &kept, u64 &hashed,
                    texture_index::recent_key **region = nullptr, const std::vector<byte_range> *only = nullptr) {
    const u64 key = region_key_of(idx, run, ram, ram_size, at, n, seed, what, kept, hashed, region, only);
    // A dump's copy of it: the renderer may hold it, a replay's will not. (A key of parts stands for those alone.)
    if (only) note_read(at, n);
    else note_read_keyed(at, n, key);
    return key;
}
} // namespace
