namespace {
// The resolves not in RAM yet that this capture sees, and the renderer's textures as counted
// (capture sets them).
std::span<const pending_surface> unsettled;

// The same list with what is worked out from it (pending_list: its slim copies, the granules it covers); null: none pending.
const pending_list *unsettled_list{};
const std::vector<pending_list::slim> no_slims;

const std::vector<pending_list::slim> &slims() { return unsettled_list ? unsettled_list->slims() : no_slims; }

// False: nothing pending reaches into [from, to) (exact); true: something may.
bool pending_covers(u64 from, u64 to) { return unsettled_list && unsettled_list->covers(from, to); }

bool unsettled_unkept{}; // any of them not kept on the GPU
u64 unkept_lo{}, unkept_hi{}; // the span of those
const std::atomic<u64> *kept_bitmap{};
} // namespace

void set_kept_bits(const std::atomic<u64> *bits) { kept_bitmap = bits; }

bool resolves_kept{};

void resolves_will_be_kept(bool kept) { resolves_kept = kept; }

namespace {
// Textures drawn from while the kept resolves in them were in more than one of the renderer's copies, a gap between those: a
// 1600x1600 shadow atlas of four 800x800 quarters, each resolved by itself, where only two that do not touch were drawn anew
// (Red Dead Redemption loading its first town: the atlas put into RAM and its quarters started again, 16 MB a time, 469
// times, one after another for 7.8 s, and the game took its GPU for hung). A resolve at such a texture's base then takes the
// whole texture as its extent, so its copy and the other quarters' are one. For so many resolves, then found again.
struct straddled_texture {
    u32 address{}, bytes{}, pitch{}, left{};
};
std::array<straddled_texture, 8> straddled{};
u32 straddled_next{};

bool straddle_on() {
    // XBOX360_STRADDLE=0: every one put into RAM, as before 2026-12-22.
    static const bool on = !(test_env("XBOX360_STRADDLE") && test_env("XBOX360_STRADDLE")[0] == '0');
    return on;
}

void note_straddled(u32 address, u32 bytes, u32 pitch) {
    const auto have = std::find_if(straddled.begin(), straddled.end(), [&](const straddled_texture &t) { return t.address == address && t.bytes == bytes; });
    (have != straddled.end() ? *have : straddled[straddled_next++ % straddled.size()]) = {address, bytes, pitch, 4096};
}
} // namespace

// Textures gathered from the renderer's copies and RAM (render_command::gathered), for the exit report.
std::atomic<u64> textures_gathered{};

bool any_page_kept(u64 begin, u64 end) {
    if (!kept_bitmap || end <= begin) return true;
    for (u64 page = begin >> 12; page <= (end - 1) >> 12;) {
        const u64 bits = kept_bitmap[page >> 6].load(std::memory_order_acquire) >> (page & 63);
        const u64 left = std::min<u64>(64 - (page & 63), ((end - 1) >> 12) - page + 1);
        if (left == 64 ? bits : bits & ((u64{1} << left) - 1)) return true;
        page += left;
    }
    return false;
}

// The resolve census's frames (XBOX360_RESOLVE_CENSUS): set by the command processor a draw at a time.
std::atomic<bool> texture_census_now{false};

namespace {
struct device_write {
    u32 begin, end;
    u64 tick;
};
std::mutex store_check_lock;
std::deque<device_write> device_writes;
std::atomic<u64> store_tick{0};

bool store_check_on() {
    static const bool on = test_env("XBOX360_STORE_CHECK") != nullptr;
    return on;
}
} // namespace

u64 store_check_tick() { return store_check_on() ? store_tick.fetch_add(1, std::memory_order_relaxed) + 1 : 0; }

void note_device_write(u32 begin, u32 end) {
    if (!store_check_on() || end <= begin) return;
    const std::lock_guard held(store_check_lock);
    device_writes.push_back({begin, end, store_tick.fetch_add(1, std::memory_order_relaxed) + 1});
    if (device_writes.size() > 200000) device_writes.pop_front();
}

void check_renderer_store(u32 begin, u32 end, u64 recorded, const char *what) {
    if (!store_check_on() || !recorded || end <= begin) return;
    static std::atomic<u32> reported{0}, checked{0};
    checked.fetch_add(1, std::memory_order_relaxed);
    const std::lock_guard held(store_check_lock);
    u64 bytes = 0;
    u32 first = 0, last = 0, writes = 0;
    for (auto it = device_writes.rbegin(); it != device_writes.rend() && it->tick > recorded; ++it)
        if (it->begin < end && it->end > begin) {
            const u32 b = std::max(it->begin, begin), e = std::min(it->end, end);
            bytes += e - b;
            first = writes ? std::min(first, b) : b;
            last = std::max(last, e);
            ++writes;
        }
    if (writes && reported.fetch_add(1, std::memory_order_relaxed) < 200)
        std::fprintf(stderr, "[xenos store check] %s into %08x-%08x lands on %u disk transfers made after its resolve was recorded "
                             "(%llu bytes, %08x-%08x)\n", what, begin, end, writes, static_cast<unsigned long long>(bytes), first, last);
}

// XBOX360_RESOLVE_CENSUS_AT=address: only that address's resolves and reads, a line a frame
// (census_tokens, gathered here and by the command processor, printed by it).
// "all": every address a resolve wrote (census_dests), each read as address:path.
u32 census_at = [] {
    const char *e = test_env("XBOX360_RESOLVE_CENSUS_AT");
    return !e ? 0u : std::strcmp(e, "all") == 0 ? ~0u : static_cast<u32>(std::strtoul(e, nullptr, 16));
}();
std::vector<std::string> census_tokens;
std::set<u32> census_dests;

namespace {
texture_index *held_textures{};

// The renderer's GPU copies of pending resolves' destinations (render_command::gpu_memory,
// texture_pending); XBOX360_NO_GPU_MEMORY=1: none (textures from pending resolves waited for).
bool gpu_memory_on() {
    static const bool off = test_env("XBOX360_NO_GPU_MEMORY") != nullptr;
    return !off;
}

// Bytes a pending resolve holds the newest of: a kept one only where its pages are still the copy's.
// (Asked for every stream and texture of every draw: where every pending resolve is kept, the pages' own bits say no at once.)
bool overlaps_pending(u32 address, u32 bytes) {
    if (!pending_covers(address, u64{address} + bytes) ||
        ((!unsettled_unkept || address >= unkept_hi || u64{address} + bytes <= unkept_lo) && !any_page_kept(address, u64{address} + bytes)))
        return false;
    const auto &all = slims();
    const pending_list::answer &here = unsettled_list->about(address, bytes);
    const u32 n = here.over_more ? static_cast<u32>(all.size()) : here.over_n;
    for (u32 k = 0; k < n; ++k)
        if (const auto &p = all[here.over_more ? k : here.over[k]];
            u64{address} < p.end && u64{address} + bytes > p.begin &&
            (!p.kept || any_page_kept(std::max<u64>(address, p.begin), std::min<u64>(u64{address} + bytes, p.end))))
            return true;
    return false;
}

void note_unkept() {
    unsettled_unkept = unsettled_list && unsettled_list->any_unkept();
    unkept_lo = unsettled_unkept ? unsettled_list->unkept_from() : ~0ull, unkept_hi = unsettled_unkept ? unsettled_list->unkept_to() : 0;
}

// Where everything pending over [address, + bytes) is memory exports' (pending_surface::exported), what they write there noted
// for the renderer to lay over the captured bytes (render_command::export_reads); else false, nothing noted. (Rise of the Tomb
// Raider moves its snow on the GPU: the particles' state in textures it has just drawn, a vertex shader exporting a vertex
// buffer from them, drawn at once. Each step had been waited for: ~14 ms of a picture's 45.) XBOX360_EXPORT_READS=0: waited
// for, as before 2026-12-16.
bool note_export_reads(u32 address, u32 bytes, i32 slot, render_command &out) {
    static const bool off = test_env("XBOX360_EXPORT_READS") && test_env("XBOX360_EXPORT_READS")[0] == '0';
    if (off || !bytes || (address & 3)) return false;
    const auto &pending = slims();
    for (const auto &p : pending)
        if (u64{address} < p.end && u64{address} + bytes > p.begin && !p.exported &&
            (!p.kept || any_page_kept(std::max<u64>(address, p.begin), std::min<u64>(u64{address} + bytes, p.end))))
            return false;
    // The newest alone where it wrote over all of it: its copy began from those before it (an export's own destination).
    for (size_t n = pending.size(); n-- > 0;) {
        const auto &p = pending[n];
        if (!p.exported || u64{address} >= p.end || u64{address} + bytes <= p.begin) continue;
        if (p.begin > address || u64{address} + bytes > p.end) break;
        out.rare_to_set().export_reads.push_back({slot, address, 0, bytes, p.serial});
        return true;
    }
    for (const auto &p : pending) {
        if (!p.exported) continue;
        const u32 b = std::max(address, p.begin), e = static_cast<u32>(std::min<u64>(u64{address} + bytes, p.end));
        if (b < e) out.rare_to_set().export_reads.push_back({slot, b, b - address, e - b, p.serial});
    }
    return true;
}

// Pages of pending kept resolves there the CPU has taken back: RAM's, among the copy's.
bool partly_taken(u32 address, u32 bytes) {
    if (!kept_bitmap || !pending_covers(address, u64{address} + bytes)) return false;
    const auto &all = slims();
    const pending_list::answer &here = unsettled_list->about(address, bytes);
    // The entries reaching in (the answer's, or all where it lists only some), each's pages asked of the bits now.
    const u32 n = here.over_more ? static_cast<u32>(all.size()) : here.over_n;
    for (u32 k = 0; k < n; ++k)
        if (const auto &p = all[here.over_more ? k : here.over[k]]; p.kept && u64{address} < p.end && u64{address} + bytes > p.begin) {
            const u64 b = std::max<u64>(address, p.begin) >> 12, e = (std::min<u64>(u64{address} + bytes, p.end) - 1) >> 12;
            for (u64 page = b; page <= e;) {
                const u64 left = std::min<u64>(64 - (page & 63), e - page + 1), all = left == 64 ? ~u64{0} : (u64{1} << left) - 1;
                if (((kept_bitmap[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & all) != all) return true;
                page += left;
            }
        }
    return false;
}

// The parts of a texture's range whose newest bytes are kept resolves', in order and apart: their pages the CPU has not taken
// back. False where one there is not kept (its bytes come to RAM by themselves).
bool gather_parts(u32 address, u32 bytes, std::vector<std::pair<u32, u32>> &parts) {
    parts.clear();
    if (!kept_bitmap || !resolves_kept) return false;
    const auto &all = slims();
    const pending_list::answer &here = unsettled_list->about(address, bytes);
    const u32 n = here.over_more ? static_cast<u32>(all.size()) : here.over_n;
    const u64 end = u64{address} + bytes;
    for (u32 k = 0; k < n; ++k) {
        const auto &p = all[here.over_more ? k : here.over[k]];
        if (address >= p.end || end <= p.begin) continue;
        if (!p.kept || !p.gpu || !p.region) return false;
        const u64 from = std::max<u64>(address, p.begin), to = std::min<u64>(end, p.end);
        for (u64 at = from; at < to;) {
            const u64 page = at >> 12, next = std::min<u64>(to, (page + 1) << 12);
            if ((kept_bitmap[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1) {
                if (!parts.empty() && parts.back().second == at) parts.back().second = static_cast<u32>(next);
                else parts.emplace_back(static_cast<u32>(at), static_cast<u32>(next));
            }
            at = next;
        }
    }
    std::ranges::sort(parts);
    size_t held = 0;
    for (size_t i = 1; i < parts.size(); ++i)
        if (parts[i].first <= parts[held].second) parts[held].second = std::max(parts[held].second, parts[i].second);
        else parts[++held] = parts[i];
    if (!parts.empty()) parts.resize(held + 1);
    return true;
}

// Whether one of the renderer's copies of kept resolves (one region) holds the newest of every byte there, none of its pages
// taken back by the CPU.
bool in_one_copy(u32 address, u32 bytes) {
    u32 region = 0;
    const auto &pending = slims();
    for (const auto &p : pending)
        if (u64{address} < p.end && u64{address} + bytes > p.begin) {
            if (!p.kept || !p.gpu || !p.region || (region && p.region != region)) return false;
            region = p.region;
        }
    if (!region || partly_taken(address, bytes)) return false;
    u64 lo = ~0ull, hi = 0;
    for (const auto &p : pending)
        if (p.region == region) lo = std::min<u64>(lo, p.begin), hi = std::max<u64>(hi, p.end);
    return lo <= address && u64{address} + bytes <= hi;
}
} // namespace
