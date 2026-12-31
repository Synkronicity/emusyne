#include <chrono>
#include "helpers/emu_rdtsc.h"
#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <deque>
#include <limits>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xenos_draw.h"
#include "xenos_export.h"
#include "xenos_texture.h"
#include "xenos_tiling.h"
#include "component/gpu/coherence/source_check.h"
#include "helpers/ram_write_log.h"
#define XXH_INLINE_ALL
#include "vendor/xxhash/xxhash.h"
#include "xenos_dump.h"

namespace XBOX360::XENOS {

namespace {

// RB_MODECONTROL's EDRAM modes (Xenia's ModeControl).
constexpr u32 MODE_COLOR_DEPTH = 4, MODE_DEPTH = 5, MODE_COPY = 6;
// VGT_DRAW_INITIATOR: the primitive (bits 0-5), where indices come from (6-7: 2 generated).
constexpr u32 SOURCE_DMA = 0, SOURCE_AUTO_INDEX = 2;
// Vertex formats (Xenia's VertexFormat) the renderer fetches.
constexpr u32 VF_8_8_8_8 = 6, VF_32_FLOAT = 36, VF_32_32_FLOAT = 37, VF_32_32_32_32_FLOAT = 38, VF_32_32_32_FLOAT = 57;

bool fail(char *why, size_t why_size, const char *what, u32 value) {
    std::snprintf(why, why_size, "Xenos draw: %s (%08x): not modelled yet", what, value);
    return false;
}

u32 swap(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

template<u32 Mode>
u32 swap_as(u32 v) {
    if constexpr (Mode == 1) return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    else if constexpr (Mode == 2) return std::byteswap(v);
    else if constexpr (Mode == 3) return (v << 16) | (v >> 16);
    else return v;
}

// index_range's scan, a swap mode a loop so it vectorizes: `reset` all ones where the strip does
// not restart (no 24-bit index equals it), a reset index left out of both bounds.
template<u32 Mode>
void index_bounds(const u8 *p, size_t size, bool index_32, u32 count, u32 reset, u32 &least_out, u32 &most_out) {
    u32 least = ~0u, most = 0;
    const size_t whole = size / 4;
    const auto low = [reset](u32 v) { return v == reset ? ~0u : v; };
    const auto high = [reset](u32 v) { return v == reset ? 0u : v; };
    if (index_32) {
        const size_t n = std::min<size_t>(count, whole);
        for (size_t i = 0; i < n; ++i) {
            u32 v;
            std::memcpy(&v, p + 4 * i, 4);
            v = swap_as<Mode>(v) & 0xffffff;
            least = std::min(least, low(v));
            most = std::max(most, high(v));
        }
    } else {
        const size_t pairs = std::min<size_t>(count / 2, whole);
        for (size_t j = 0; j < pairs; ++j) {
            u32 w;
            std::memcpy(&w, p + 4 * j, 4);
            w = swap_as<Mode>(w);
            const u32 a = w & 0xffff, b = w >> 16;
            least = std::min(least, std::min(low(a), low(b)));
            most = std::max(most, std::max(high(a), high(b)));
        }
        // A last index alone (an odd count), or a word the capture cut short.
        const u32 i = static_cast<u32>(2 * pairs);
        if (i < count && 4 * pairs < size) {
            u32 w = 0;
            std::memcpy(&w, p + 4 * pairs, std::min<size_t>(4, size - 4 * pairs));
            w = swap_as<Mode>(w);
            least = std::min(least, low(w & 0xffff));
            most = std::max(most, high(w & 0xffff));
            if (i + 1 < count) {
                least = std::min(least, low(w >> 16));
                most = std::max(most, high(w >> 16));
            }
        }
    }
    least_out = least;
    most_out = most;
}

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

// Textures drawn from while the kept resolves in them were in more than one of the renderer's copies, a gap between those: a
// 1600x1600 shadow atlas of four 800x800 quarters, each resolved by itself, where only two that do not touch were drawn anew
// (Red Dead Redemption loading its first town: the atlas put into RAM and its quarters started again, 16 MB a time, 469
// times, one after another for 7.8 s, and the game took its GPU for hung). A resolve at such a texture's base then takes the
// whole texture as its extent, so its copy and the other quarters' are one. For so many resolves, then found again.
namespace {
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

bool copy_memory(const u8 *ram, u64 ram_size, u32 address, u32 bytes, render_command &out, i32 &index, const char *what,
                 char *why, size_t why_size) {
    if (u64{address} + bytes > ram_size) {
        std::snprintf(why, why_size, "Xenos draw: %s at %08x (%u bytes) is outside RAM", what, address, bytes);
        return false;
    }
    for (size_t i = 0; i < out.memory.size(); ++i)
        if (out.memory[i].address == address && out.memory[i].bytes.size() == bytes) {
            index = static_cast<i32>(i);
            return true;
        }
    index = static_cast<i32>(out.memory.size());
    note_read(address, bytes);
    // XBOX360_COPY_CENSUS=1: the bytes captured, by what, printed each 1 GB.
    static const bool census = test_env("XBOX360_COPY_CENSUS") != nullptr;
    if (census) {
        static std::map<std::string, std::pair<u64, u64>> by_what;
        // The distinct places copied (address and length) and their bytes: what a cache of them would
        // copy once in the window.
        static std::map<std::string, std::map<std::pair<u32, u32>, u32>> places;
        static u64 total = 0;
        auto &[n, b] = by_what[what];
        ++n;
        b += bytes;
        ++places[what][{address, bytes}];
        if ((total += bytes) >= (u64{1} << 30)) {
            std::fprintf(stderr, "[xenos copy] the last GB:");
            for (const auto &[w, v] : by_what) {
                u64 distinct_bytes = 0;
                for (const auto &[at, times] : places[w]) distinct_bytes += at.second;
                std::fprintf(stderr, " %s %llu (%.0f MB; %zu places, %.0f MB);", w.c_str(), static_cast<unsigned long long>(v.first),
                             v.second / 1048576.0, places[w].size(), distinct_bytes / 1048576.0);
            }
            std::fprintf(stderr, "\n");
            // The places that copied the most bytes, of each kind.
            for (const auto &[w, m] : places) {
                std::vector<std::pair<u64, std::pair<u32, u32>>> top;
                for (const auto &[at, times] : m) top.push_back({u64{times} * at.second, at});
                std::sort(top.rbegin(), top.rend());
                std::fprintf(stderr, "[xenos copy]   %s, the most:", w.c_str());
                for (size_t i = 0; i < top.size() && i < 6; ++i)
                    std::fprintf(stderr, " %08x+%x x%llu (%.0f MB);", top[i].second.first, top[i].second.second,
                                 static_cast<unsigned long long>(top[i].first / top[i].second.second), top[i].first / 1048576.0);
                std::fprintf(stderr, "\n");
            }
            by_what.clear();
            places.clear();
            total = 0;
        }
    }
    out.memory.push_back({address, std::vector<u8>(ram + address, ram + address + bytes)});
    return true;
}

bool vertex_format_known(u32 f) {
    // Xenia's VertexFormat numbers (xenos.vert's xenos_vertex_fetch decodes each): 8:8:8:8, the
    // packed 2:10:10:10, 10:11:11 and 11:11:10, 16:16 and 16:16:16:16 (integer and half float), the
    // whole 32-bit integers, and the 32-bit floats.
    switch (f) {
        case VF_8_8_8_8: case 7: case 16: case 17: case 25: case 26: case 31: case 32: case 33: case 34: case 35:
        case VF_32_FLOAT: case VF_32_32_FLOAT: case VF_32_32_32_32_FLOAT: case VF_32_32_32_FLOAT: return true;
        default: return false;
    }
}

// Whether every vertex fetch's index is the vertex's own: r0.x as the vertex shader starts
// (xenos_shader_spirv.cpp), nothing written to it before the fetch, and no fetch in a loop (a later
// iteration's may follow a write). Then a draw's fetches reach only its index range of each buffer.
bool fetches_by_vertex_index(const UCODE::program &p, u64 met) {
    bool intact = true;
    u32 depth = 0;
    for (const auto &st : p.steps) {
        if (!UCODE::runs(st, met)) continue;
        switch (st.what) {
            case UCODE::step::kind::vertex_fetch:
                if (!intact || depth || st.vfetch.src_reg != 0 || st.vfetch.src_component != 0) return false;
                if (st.vfetch.dst_reg == 0 && st.vfetch.dst_swizzle[0] != UCODE::KEEP) intact = false;
                break;
            case UCODE::step::kind::texture_fetch:
                if (st.tfetch.dst_reg == 0 && st.tfetch.dst_swizzle[0] != UCODE::KEEP) intact = false;
                break;
            case UCODE::step::kind::alu:
                if (!st.op.exporting && ((st.op.vector_dest == 0 && (st.op.vector_mask & 1)) || (st.op.scalar_dest == 0 && (st.op.scalar_mask & 1))))
                    intact = false;
                break;
            case UCODE::step::kind::loop_start: ++depth; break;
            case UCODE::step::kind::loop_end: --depth; break;
            case UCODE::step::kind::export_end:
            case UCODE::step::kind::save_predicate: break;
        }
    }
    return true;
}

} // namespace

// A format's components (0: not known here), and whether it holds whole numbers a fetch may read as integers.
static constexpr u32 fetch_components(u32 format) {
    switch (format) {
        case 33: case 36: return 1;
        case 25: case 31: case 34: case 37: return 2;
        case 16: case 17: case 57: return 3;
        case 6: case 7: case 26: case 32: case 35: case 38: return 4;
        default: return 0;
    }
}
static constexpr bool fetch_whole_numbers(u32 format) { return format == 6 || format == 25 || format == 26 || (format >= 33 && format <= 35); }

void index_ranges(std::span<const index_term> terms, std::span<const float> constants, u32 lo, u32 hi, std::span<index_span> out) {
    using op = index_term::op;
    const double first = lo, last = hi;
    // (A float operation's rounding, the GPU's or the Xenos's: four times a float's.)
    const auto rounded = [](index_span v) {
        const double by = std::max(std::fabs(v.least), std::fabs(v.most)) * 0x1p-22;
        v.least -= by, v.most += by, v.rest_least -= by, v.rest_most += by;
        return v;
    };
    const auto flat = [](double least, double most) { return index_span{least, most, 0, least, most, true}; };
    // The tighter of a term's own bounds and those its line gives.
    const auto tight = [&](index_span v) {
        const double a = v.slope * first, b = v.slope * last;
        v.least = std::max(v.least, std::min(a, b) + v.rest_least), v.most = std::min(v.most, std::max(a, b) + v.rest_most);
        return v;
    };
    const auto minus = [](const index_span &v) { return index_span{-v.most, -v.least, -v.slope, -v.rest_most, -v.rest_least, v.known}; };
    const auto sum = [](const index_span &a, const index_span &b) {
        return index_span{a.least + b.least, a.most + b.most, a.slope + b.slope, a.rest_least + b.rest_least, a.rest_most + b.rest_most, true};
    };
    const auto times = [&](const index_span &a, const index_span &b) {
        const auto by = [](const index_span &v, double k) {
            return k >= 0 ? index_span{v.least * k, v.most * k, v.slope * k, v.rest_least * k, v.rest_most * k, true}
                          : index_span{v.most * k, v.least * k, v.slope * k, v.rest_most * k, v.rest_least * k, true};
        };
        if (a.least == a.most) return by(b, a.least);
        if (b.least == b.most) return by(a, b.least);
        const double p[4] = {a.least * b.least, a.least * b.most, a.most * b.least, a.most * b.most};
        return flat(*std::min_element(p, p + 4), *std::max_element(p, p + 4));
    };
    for (size_t n = 0; n < terms.size() && n < out.size(); ++n) {
        const index_term &t = terms[n];
        index_span v{};
        const auto in = [&](u32 k) {
            const auto &o = t.in[k];
            index_span x = o.at < n ? out[o.at] : index_span{};
            if (o.absolute && x.least < 0) x = x.most <= 0 ? minus(x) : index_span{0, std::max(-x.least, x.most), 0, 0, std::max(-x.least, x.most), x.known};
            return o.negate ? minus(x) : x;
        };
        const auto both = [&](u32 i, u32 j) { return in(i).known && in(j).known; };
        switch (t.what) {
            case op::INDEX: v = {first, last, 1, 0, 0, true}; break;
            case op::FLAG: v = flat(0, 1); break;
            case op::CONSTANT:
                if (n < constants.size() && std::isfinite(constants[n])) v = flat(constants[n], constants[n]);
                break;
            case op::ADD: if (both(0, 1)) v = rounded(sum(in(0), in(1))); break;
            case op::MUL: if (both(0, 1)) v = rounded(times(in(0), in(1))); break;
            case op::MAD: if (both(0, 1) && in(2).known) v = rounded(sum(rounded(times(in(0), in(1))), in(2))); break;
            case op::MAX: if (both(0, 1)) v = flat(std::max(in(0).least, in(1).least), std::max(in(0).most, in(1).most)); break;
            case op::MIN: if (both(0, 1)) v = flat(std::min(in(0).least, in(1).least), std::min(in(0).most, in(1).most)); break;
            case op::EITHER: if (both(1, 2)) v = flat(std::min(in(1).least, in(2).least), std::max(in(1).most, in(2).most)); break;
            case op::FLOOR: case op::TRUNC:
                if (v = in(0); v.known) {
                    const bool down = t.what == op::FLOOR || v.most >= 0, up = t.what == op::TRUNC && v.least < 0;
                    v.least = t.what == op::FLOOR ? std::floor(v.least) : std::trunc(v.least), v.most = t.what == op::FLOOR ? std::floor(v.most) : std::trunc(v.most);
                    v.rest_least -= down, v.rest_most += up;
                }
                break;
        }
        if (v.known) v = tight(v);
        if (v.known && t.clamp) v = flat(std::clamp(v.least, 0.0, 1.0), std::clamp(v.most, 0.0, 1.0));
        out[n] = v;
    }
}

void fetch_indices(const UCODE::program &p, u64 met, std::vector<fetch_index> &kinds, std::vector<index_term> *terms) {
    kinds.clear();
    // What each temporary's component holds, as far as a fetch's index goes.
    std::array<std::array<fetch_index, 4>, 64> held{};
    held[0][0] = {FETCH_BY_VERTEX, 0, 0};
    u32 depth = 0;
    // A write that may not happen (predicated, jumped over, or in a loop whose earlier turns a fetch may follow) leaves
    // the component known only where it held the same before.
    const auto write = [&](u32 r, u32 c, fetch_index to, bool sure) {
        if (r >= held.size()) return;
        fetch_index &h = held[r][c];
        h = (sure && !depth) || h == to ? to : fetch_index{};
    };
    const auto flag_vector = [](u32 op) { return op == UCODE::V_SEQ || op == UCODE::V_SGT || op == UCODE::V_SGE || op == UCODE::V_SNE; };
    const auto flag_scalar = [](u32 op) { return op >= 7 && op <= 10; }; // seqs, sgts, sges, snes
    constexpr fetch_index FLAG{FETCH_BY_FLAG, 0, 0};
    // A vector mul's component `c`: the vertex's own index times a constant's component, or not known.
    const auto scaled = [&](const UCODE::alu &op, u32 c) -> fetch_index {
        for (u32 k = 0; k < 2; ++k) {
            const auto &r = op.src[k], &q = op.src[1 - k]; // the temporary and the constant
            if (!r.temporary || q.temporary || r.negate || r.absolute || q.negate || q.absolute || q.relative || q.loop_relative) continue;
            if (r.index >= held.size() || q.index > 0xff || held[r.index][r.swizzle[c] & 3].kind != FETCH_BY_VERTEX) continue;
            return {FETCH_BY_SCALED, static_cast<u8>(q.swizzle[c] & 3), static_cast<u16>(q.index)};
        }
        return {};
    };
    // BY_TERM: the values made of the index, flags and constants, each once.
    using term_op = index_term::op;
    if (terms) *terms = {index_term{term_op::INDEX}, index_term{term_op::FLAG}};
    constexpr int NONE = -1;
    const auto term = [&](const index_term &t) -> int {
        if (const auto at = std::find(terms->begin(), terms->end(), t); at != terms->end()) return static_cast<int>(at - terms->begin());
        if (terms->size() >= INDEX_TERMS) return NONE;
        terms->push_back(t);
        return static_cast<int>(terms->size() - 1);
    };
    const auto constant = [&](u32 index, u32 component) {
        index_term t{term_op::CONSTANT};
        t.component = static_cast<u8>(component), t.constant = static_cast<u16>(index);
        return term(t);
    };
    const auto operand = [&](const UCODE::alu::source &s, u32 component) -> int {
        if (!s.temporary) return s.relative || s.loop_relative || s.index > 0xff ? NONE : constant(s.index, component);
        const fetch_index h = s.index < held.size() ? held[s.index][component] : fetch_index{};
        switch (h.kind) {
            case FETCH_BY_VERTEX: return 0;
            case FETCH_BY_FLAG: return 1;
            case FETCH_BY_TERM: return h.from;
            case FETCH_BY_SCALED:
                if (const int c = constant(h.from, h.component); c != NONE) {
                    index_term t{term_op::MUL};
                    t.in[1].at = static_cast<u8>(c);
                    return term(t);
                }
                return NONE;
            default: return NONE;
        }
    };
    // An operation's result: `component` picks each source's.
    const auto made = [&](term_op what, std::initializer_list<std::pair<const UCODE::alu::source *, u32>> of, bool clamp, bool less = false) -> fetch_index {
        if (!terms) return {};
        index_term t{what};
        t.clamp = clamp;
        u32 n = 0;
        for (const auto &[s, component] : of) {
            if (what == term_op::EITHER && !n) { // (the operand compared: only which of the others it picks)
                ++n;
                continue;
            }
            const int at = operand(*s, component);
            if (at == NONE) return {};
            t.in[n] = {static_cast<u8>(at), s->negate != (less && n == 1), s->absolute}, ++n;
        }
        const int at = term(t);
        return at == NONE ? fetch_index{} : fetch_index{FETCH_BY_TERM, 0, static_cast<u16>(at)};
    };
    const auto vector_result = [&](const UCODE::alu &op, u32 c) -> fetch_index {
        const auto &a = op.src[0], &b = op.src[1], &d = op.src[2];
        const std::pair<const UCODE::alu::source *, u32> x{&a, a.swizzle[c] & 3}, y{&b, b.swizzle[c] & 3}, z{&d, d.swizzle[c] & 3};
        switch (op.vector_op) {
            case UCODE::V_ADD: return made(term_op::ADD, {x, y}, op.vector_clamp);
            case UCODE::V_MUL: return made(term_op::MUL, {x, y}, op.vector_clamp);
            case UCODE::V_MAX: return made(term_op::MAX, {x, y}, op.vector_clamp);
            case UCODE::V_MIN: return made(term_op::MIN, {x, y}, op.vector_clamp);
            case UCODE::V_FRC: return FLAG;
            case UCODE::V_TRUNC: return made(term_op::TRUNC, {x}, op.vector_clamp);
            case UCODE::V_FLOOR: return made(term_op::FLOOR, {x}, op.vector_clamp);
            case UCODE::V_MAD: return made(term_op::MAD, {x, y, z}, op.vector_clamp);
            case UCODE::V_CND_EQ: case UCODE::V_CND_GE: case UCODE::V_CND_GT: return made(term_op::EITHER, {x, y, z}, op.vector_clamp);
            default: return {};
        }
    };
    const auto scalar_result = [&](const UCODE::alu &op) -> fetch_index {
        const std::pair<const UCODE::alu::source *, u32> x{&op.scalar_a, op.scalar_a.component & 3}, y{&op.scalar_b, op.scalar_b.component & 3};
        switch (op.scalar_op) { // (UCODE's numbers: adds, muls, maxs, mins, frcs, truncs, floors, subs, and with a constant)
            case 0: case 44: case 45: return made(term_op::ADD, {x, y}, op.scalar_clamp);
            case 2: case 42: case 43: return made(term_op::MUL, {x, y}, op.scalar_clamp);
            case 5: return made(term_op::MAX, {x, y}, op.scalar_clamp);
            case 6: return made(term_op::MIN, {x, y}, op.scalar_clamp);
            case 11: return FLAG;
            case 12: return made(term_op::TRUNC, {x}, op.scalar_clamp);
            case 13: return made(term_op::FLOOR, {x}, op.scalar_clamp);
            case 25: case 46: case 47: return made(term_op::ADD, {x, y}, op.scalar_clamp, true);
            default: return {};
        }
    };
    for (const auto &st : p.steps) {
        const bool runs = UCODE::runs(st, met);
        const bool sure = !st.predicated && !st.saved;
        if (st.what == UCODE::step::kind::vertex_fetch) {
            fetch_index mine{};
            if (runs) {
                const auto &f = st.vfetch;
                if (!depth && f.src_reg < held.size()) mine = held[f.src_reg][f.src_component & 3];
                const u32 count = fetch_components(f.format);
                const bool whole = fetch_whole_numbers(f.format);
                for (u32 c = 0; c < 4; ++c) {
                    const u8 from = f.dst_swizzle[c];
                    if (from == UCODE::KEEP) continue;
                    fetch_index to{};
                    if (from == UCODE::ZERO || from == UCODE::ONE || (from < 4 && count && from >= count)) to = FLAG;
                    else if (from < 4 && whole && !f.integer && !f.is_signed) to = FLAG;
                    else if (from < 4 && whole && f.integer && mine.kind == FETCH_BY_VERTEX && sure && !depth && kinds.size() < 0xffff)
                        to = {FETCH_BY_FETCHED, from, static_cast<u16>(kinds.size())};
                    write(f.dst_reg, c, to, sure);
                }
            }
            kinds.push_back(mine);
            continue;
        }
        if (!runs) continue;
        switch (st.what) {
            case UCODE::step::kind::texture_fetch:
                for (u32 c = 0; c < 4; ++c)
                    if (st.tfetch.dst_swizzle[c] != UCODE::KEEP) write(st.tfetch.dst_reg, c, {}, sure);
                break;
            case UCODE::step::kind::alu:
                if (st.op.exporting) break;
                {
                    // (Every component reads the registers as they were before the instruction.)
                    std::array<fetch_index, 4> to{};
                    for (u32 c = 0; c < 4; ++c) {
                        if (!((st.op.vector_mask >> c) & 1)) continue;
                        to[c] = flag_vector(st.op.vector_op) ? FLAG : st.op.vector_op == UCODE::V_MUL && !st.op.vector_clamp ? scaled(st.op, c) : fetch_index{};
                        if (to[c].kind == FETCH_BY_OTHER && terms) to[c] = vector_result(st.op, c);
                    }
                    const fetch_index scalar = flag_scalar(st.op.scalar_op) ? FLAG : terms && st.op.scalar_mask ? scalar_result(st.op) : fetch_index{};
                    for (u32 c = 0; c < 4; ++c)
                        if ((st.op.vector_mask >> c) & 1) write(st.op.vector_dest, c, to[c], sure);
                    for (u32 c = 0; c < 4; ++c)
                        if ((st.op.scalar_mask >> c) & 1) write(st.op.scalar_dest, c, scalar, sure);
                }
                break;
            case UCODE::step::kind::loop_start: ++depth; break;
            case UCODE::step::kind::loop_end: --depth; break;
            default: break;
        }
    }
    if (!terms) return;
    // Those the fetches need alone, in their order (an operation's come before it).
    std::vector<u8> needed(terms->size());
    for (const fetch_index &k : kinds)
        if (k.kind == FETCH_BY_TERM) needed[k.from] = 1;
    for (size_t n = terms->size(); n--;)
        if (needed[n])
            for (const auto &o : (*terms)[n].in) needed[o.at] = 1; // (an unused operand's names term 0, the index)
    std::vector<u8> now(terms->size());
    u32 left = 0;
    for (size_t n = 0; n < terms->size(); ++n) {
        if (!needed[n]) continue;
        index_term t = (*terms)[n];
        for (auto &o : t.in) o.at = now[o.at];
        now[n] = static_cast<u8>(left), (*terms)[left++] = t;
    }
    terms->resize(left);
    for (fetch_index &k : kinds)
        if (k.kind == FETCH_BY_TERM) k.from = now[k.from];
}

bool fetched_extent(const u8 *ram, u64 ram_bytes, u32 words, u32 endian, u32 stride, u32 offset, u32 format, bool is_signed, u32 component, u32 lo, u32 hi,
                    i64 &least, i64 &most) {
    if (!fetch_whole_numbers(format) || component >= fetch_components(format) || hi < lo || hi - lo > 65536) return false;
    // Its word of the element, the field's low bit there and its width.
    const u32 word = format == 26 ? component / 2 : format >= 33 ? component : 0;
    const u32 bits = format == 6 ? 8 : format >= 33 ? 32 : 16, shift = format == 6 ? 8 * component : format >= 33 ? 0 : 16 * (component & 1);
    least = INT64_MAX, most = INT64_MIN;
    for (u64 v = lo; v <= hi; ++v) {
        const u64 at = v * stride + offset + word;
        u32 w = 0; // (past the stream's size the fetch reads 0)
        if (at < words) {
            if (4 * at + 4 > ram_bytes) return false;
            std::memcpy(&w, ram + 4 * at, 4);
            w = swap(w, endian);
        }
        const u32 field = bits == 32 ? w : (w >> shift) & ((1u << bits) - 1);
        const i64 value = !is_signed ? i64{field} : bits == 32 ? i64{static_cast<i32>(field)} : i64{static_cast<i32>(field << (32 - bits)) >> (32 - bits)};
        least = std::min(least, value), most = std::max(most, value);
    }
    return true;
}

namespace {

// The vertex indices a draw reaches, VGT_INDX_OFFSET added (xenos.vert adds it to every index):
// its indices' least and greatest, decoded as the renderer decodes them (24 bits, a reset index
// left out where restart is on), or those it generates. False where it reaches none.
// Its captured indices' least and greatest as stored (no offset added); least over greatest where it has none.
void index_extent(const render_command &out, u32 &least_out, u32 &most_out);
bool index_range(const render_command &out, u32 &lo, u32 &hi) {
    const u32 count = out.initiator >> 16, base = out.reg(CTX::VGT_INDX_OFFSET);
    if (!count) return false;
    if (out.indices < 0 && !out.index_key) {
        lo = base;
        hi = base + count - 1;
        return hi >= lo;
    }
    u32 least = out.index_least, most = out.index_most; // kept indices: their extent came with the key
    if (out.indices >= 0) index_extent(out, least, most);
    if (least > most) return false;
    lo = least + base;
    hi = most + base;
    return hi >= lo;
}

void index_extent(const render_command &out, u32 &least_out, u32 &most_out) {
    const u32 count = out.initiator >> 16;
    const auto &bytes = out.memory[static_cast<size_t>(out.indices)].bytes;
    const bool restart = (out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1;
    const u32 reset = out.reg(CTX::VGT_MULTI_PRIM_IB_RESET_INDX) & 0xffffff;
    u32 least = ~0u, most = 0;
    const u32 reset_as = restart ? reset : 0xffffffffu;
    const u8 *p = bytes.data();
    switch (out.index_endian & 3) {
        case 1: index_bounds<1>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
        case 2: index_bounds<2>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
        case 3: index_bounds<3>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
        default: index_bounds<0>(p, bytes.size(), out.index_32, count, reset_as, least, most); break;
    }
    least_out = least, most_out = most;
}

// A region's key in the index (`run`, cleared past its limit: texture_index's run or buffer_run):
// its bytes hashed with `seed`, or its last hash kept where the RAM write log saw no store to it since. `seed` must tell regions at one address
// apart (a texture's layout, a buffer's length). The log's session for this run of the ring is
// opened by the first. `kept` and `hashed` count which; `what` names the region where
// XBOX360_VERIFY_WRITE_LOG=1 (every kept key hashed anyway) finds a write the log missed.
namespace {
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

// The vertex buffers a shader's fetches read: where every fetch is by the vertex's own index, only
// the words the draw's index range reaches (from the least index's fetch to the greatest's, four
// words past each fetch's offset), the rest left out (vertex_skip); else the whole buffer. A pixel
// shader's fetches (`ps`, by indices it computes) take their buffers whole.
// The counter's ticks now, for a capture's parts (render_command::capture_parts).
inline u64 part_ticks() {
    if constexpr (!CAPTURE_TIMES) return 0;
    u64 t;
    t = emu_rdtsc();
    return t;
}
struct part_timer {
    u32 &into;
    u64 from = part_ticks();
    ~part_timer() {
        if constexpr (CAPTURE_TIMES) into += static_cast<u32>(part_ticks() - from);
    }
};

// A buffer's key seen before (then no longer counted as seen once: it is about to be held); a first sight is noted.
bool seen_before(texture_index &idx, u64 key) {
    if (idx.buffers_seen_once.size() > (size_t{1} << 20)) idx.buffers_seen_once.clear();
    if (idx.buffers_seen_once.insert(key).second) return false;
    idx.buffers_seen_once.erase(key);
    return true;
}

// A buffer the renderer keeps from this draw on (its bytes ride with the draw's command); the least recently used dropped
// past the limit. Its entry.
texture_index::entry &hold_buffer(texture_index &idx, u64 key, u64 bytes) {
    auto &entry = idx.held_buffers.at(key);
    entry.bytes = bytes, entry.used = ++idx.use;
    idx.buffers_by_use.emplace(entry.used, key);
    idx.held_buffer_bytes += bytes;
    idx.buffers_added.push_back(key);
    if (!idx.buffers_dropped.empty())
        if (const auto again = std::find(idx.buffers_dropped.begin(), idx.buffers_dropped.end(), key); again != idx.buffers_dropped.end())
            idx.buffers_dropped.erase(again);
    while (idx.held_buffer_bytes > texture_index::BUFFER_LIMIT && idx.held_buffers.size() > 1 && !idx.buffers_by_use.empty()) {
        const auto [used, oldest] = idx.buffers_by_use.top();
        const auto *const it = idx.held_buffers.find(oldest);
        if (it && it->used == used && oldest == key) break;
        idx.buffers_by_use.pop();
        if (!it) continue; // taken back
        if (it->used != used) {
            idx.buffers_by_use.emplace(it->used, oldest);
            continue;
        }
        idx.held_buffer_bytes -= it->bytes;
        idx.held_buffers.erase(oldest);
        idx.buffers_dropped.push_back(oldest);
    }
    return entry;
}

// fetched_extent's answer for a draw (stream `g` at `base`, `words` long), kept while the write log vouches for what was scanned
// (texture_index::known_extent).
static bool draw_extent(texture_index *idx, const u8 *ram, u64 ram_size, u32 base, u32 words, u32 endian, const shader::vertex_read &g, bool is_signed,
                        u32 component, u32 lo, u32 hi, i64 &least, i64 &most) {
    const auto scan = [&] { return fetched_extent(ram + base, ram_size - base, words, endian, g.stride, g.offset, g.format, is_signed, component, lo, hi, least, most); };
    auto &log = jsm::g_ram_write_log;
    if (!idx || recent_keys_off() || !log.active()) return scan();
    if (!idx->session_open) {
        log.begin_session();
        idx->session_open = true;
    }
    // The words its elements lie in (those of the stream).
    const u64 first = std::min<u64>(u64{lo} * g.stride + g.offset, words), end = std::min<u64>(u64{hi} * g.stride + g.offset + 4, words);
    if (end <= first || !log.in_session()) return scan();
    const u32 at = base + static_cast<u32>(4 * first), n = static_cast<u32>(4 * (end - first));
    const u32 what[8] = {base, words, endian | (is_signed ? 4u : 0u) | component << 3, g.stride, g.offset, g.format, lo, hi};
    const u64 where = XXH3_64bits(what, sizeof what) | 1; // (never 0: an empty place's)
    if (idx->extents.empty()) idx->extents.resize(size_t{2} << texture_index::EXTENT_SETS_LOG2);
    texture_index::known_extent *const set = &idx->extents[2 * (where >> (64 - texture_index::EXTENT_SETS_LOG2))];
    const u64 changes = log.changes(ram + at, n); // (read before the question, as an answer kept with it needs)
    for (auto *r = set; r < set + 2; ++r) {
        if (r->where != where || r->forgotten != idx->forgotten) continue;
        if (r->changes != changes && !(r->stamp && log.unwritten(ram + at, n, r->stamp))) break;
        r->changes = changes;
        ++idx->extents_kept;
        least = r->least, most = r->most;
        return r->known;
    }
    // Watched before it is read: a store while it is scanned makes the next draw scan again. (Scanned just now: its pages are
    // asked about at the next draw.)
    const u64 stamp = coherence::source_check::log_watch(ram, ram_size, at, n);
    const bool known = scan();
    ++idx->extents_scanned;
    texture_index::known_extent *const r = set[1].where == where ? set + 1 : set;
    if (r == set && set[0].where != where) set[1] = set[0];
    *r = {where, ~u64{0}, stamp, least, most, idx->forgotten, known};
    return known;
}

// A float constant of the vertex shader's as the draw has it (render_command::take_constants), where it was taken for `s`.
static bool vertex_constant(const render_command &out, const shader &s, u32 index, u32 component, float &value) {
    if (out.taken_vs != &s) return false;
    u32 at = 0;
    for (const auto &[first, count] : s.constant_runs) {
        if (index >= first && index - first < count) {
            const size_t word = 4 * size_t{at + index - first} + component;
            if (word >= out.alu_vs) return false;
            __builtin_memcpy(&value, out.alu.data() + word, 4);
            return true;
        }
        at += count;
    }
    return false;
}

bool copy_vertices(const shader &s, u64 met, const shader *ps, u64 ps_met, const u8 *ram, u64 ram_size, render_command &out, char *why,
                   size_t why_size) {
    u32 lo = 0, hi = 0;
    if (!s.fetch_index_known || s.fetch_index_met != met) {
        fetch_indices(s.program, met, s.fetch_index, &s.index_terms);
        s.fetch_index_met = met, s.fetch_index_known = true;
    }
    // XBOX360_FETCH_FLAGS=0 (a test switch): a fetch by a comparison's result or by a fetched integer takes its buffer whole.
    // (Not quite as before the kinds: the draw's other slots are still ranged one by one, where one such fetch had made every
    // buffer of the draw whole.)
    static const bool flags = !(test_env("XBOX360_FETCH_FLAGS") && test_env("XBOX360_FETCH_FLAGS")[0] == '0');
    const bool ranged = index_range(out, lo, hi);
    // (A bit a slot; `first` and `end` those of the slots used alone: a draw has a few of the 96.)
    std::array<u64, 96> first, end;
    std::array<u32, 3> used{}, whole{};
    const auto use = [&](u32 slot) {
        u32 &bits = used[slot / 32];
        if (!(bits >> slot % 32 & 1)) bits |= 1u << slot % 32, first[slot] = ~0ull, end[slot] = 0;
    };
    const auto each = [&](const auto &f) {
        for (u32 w = 0; w < used.size(); ++w)
            for (u32 left = used[w]; left; left &= left - 1)
                if (!f(32 * w + static_cast<u32>(std::countr_zero(left)))) return false;
        return true;
    };
    // The extents found for this draw (fetched_extent): a shader's fetches by one component are several.
    struct extent {
        u16 from;
        u8 component;
        bool known;
        u64 least, most;
    };
    std::array<extent, 4> extents;
    u32 extent_count = 0;
    // The bounds of the fetches' terms for this draw (BY_TERM), worked out at the first.
    std::array<index_span, INDEX_TERMS> spans;
    bool spans_known = false;
    for (size_t n = 0; n < s.vertex_reads.size(); ++n) {
        const auto &f = s.vertex_reads[n];
        if (!shader::runs(f.guard, met)) continue;
        if (!vertex_format_known(f.format)) return fail(why, why_size, "a vertex fetch's format", f.format);
        if (f.exp_adjust) return fail(why, why_size, "a vertex fetch's exponent adjust", static_cast<u32>(f.exp_adjust));
        use(f.slot);
        // The elements this fetch can reach: the draw's own indices, 0 and 1, those an earlier fetch's component names, or
        // any (the slot whole).
        const fetch_index by = n < s.fetch_index.size() ? s.fetch_index[n] : fetch_index{};
        u64 from = 0, to = 0;
        bool known = false;
        if (by.kind == FETCH_BY_VERTEX) known = ranged, from = lo, to = hi;
        else if (by.kind == FETCH_BY_FLAG) known = flags, to = 1;
        else if (by.kind == FETCH_BY_SCALED && flags && ranged) {
            // Between its ends' products, one more either way (the product's rounding, the fetch's floor or round).
            float scale = 0;
            if (vertex_constant(out, s, by.from, by.component, scale) && std::isfinite(scale) && std::fabs(scale) <= 65536.0f) {
                const double a = static_cast<double>(lo) * scale, b = static_cast<double>(hi) * scale;
                const double least = std::floor(std::min(a, b)) - 1, most = std::ceil(std::max(a, b)) + 1;
                if (most >= 0 && most < 16777216.0) known = true, from = least > 0 ? static_cast<u64>(least) : 0, to = static_cast<u64>(most);
            }
        }
        else if (by.kind == FETCH_BY_TERM && flags && ranged && by.from < s.index_terms.size()) {
            if (!spans_known) {
                std::array<float, INDEX_TERMS> values{};
                for (size_t k = 0; k < s.index_terms.size(); ++k)
                    if (const index_term &t = s.index_terms[k]; t.what == index_term::op::CONSTANT && !vertex_constant(out, s, t.constant, t.component, values[k]))
                        values[k] = std::numeric_limits<float>::quiet_NaN();
                index_ranges(s.index_terms, values, lo, hi, spans);
                spans_known = true;
            }
            // (Either way the fetch makes a whole number of it.)
            if (const index_span &v = spans[by.from]; v.known && v.most >= 0 && v.most < 16777215.0 && v.least <= v.most)
                known = true, from = v.least > 0 ? static_cast<u64>(v.least) : 0, to = static_cast<u64>(std::ceil(v.most));
        }
        else if (by.kind == FETCH_BY_FETCHED && flags && ranged && by.from < s.vertex_reads.size() && by.from < s.vertex_steps.size()) {
            const extent *e = nullptr;
            for (u32 k = 0; k < extent_count && !e; ++k)
                if (extents[k].from == by.from && extents[k].component == by.component) e = &extents[k];
            extent found{by.from, by.component, false, 0, 0};
            if (!e) {
                // The earlier fetch's stream as RAM holds it (one a pending resolve or export still owes is not read here).
                const auto &g = s.vertex_reads[by.from];
                const u32 d0 = out.fetch[2 * g.slot], d1 = out.fetch[2 * g.slot + 1], base = d0 & ~3u, words = (d1 >> 2) & 0xffffff;
                i64 least = 0, most = 0;
                if ((d0 & 3) == 3 && u64{base} + 4ull * words <= ram_size && !overlaps_pending(base, 4 * words) &&
                    draw_extent(held_textures, ram, ram_size, base, words, d1 & 3, g, s.program.steps[s.vertex_steps[by.from]].vfetch.is_signed, by.component, lo, hi,
                                least, most) &&
                    least >= 0 && most < (i64{1} << 24))
                    found.known = true, found.least = static_cast<u64>(least), found.most = static_cast<u64>(most);
                if (extent_count < extents.size()) extents[extent_count++] = found;
                e = &found;
            }
            known = e->known, from = e->least, to = e->most;
        }
        if (!known) {
            whole[f.slot / 32] |= 1u << f.slot % 32;
            continue;
        }
        first[f.slot] = std::min(first[f.slot], from * f.stride + f.offset);
        end[f.slot] = std::max(end[f.slot], to * f.stride + f.offset + 4);
    }
    if (ps)
        for (const auto &f : ps->vertex_reads) {
            if (!shader::runs(f.guard, ps_met)) continue;
            if (!vertex_format_known(f.format)) return fail(why, why_size, "a pixel shader's vertex fetch's format", f.format);
            if (f.exp_adjust) return fail(why, why_size, "a pixel shader's vertex fetch's exponent adjust", static_cast<u32>(f.exp_adjust));
            use(f.slot), whole[f.slot / 32] |= 1u << f.slot % 32;
            report_unmodelled("xenos draw", "a vertex fetch in a pixel shader: its buffer whole, from the draw's vertex memory, by slot", f.slot);
        }
    // Where a stream is a pending memory export's, the renderer gathers the draw's streams before its turn (export_reads):
    // every one's bytes here, none by the key of a kept buffer an earlier command may still bring.
    bool reads_exports = false;
    if (unsettled_unkept)
        each([&](u32 slot) {
            const u64 at = out.fetch[2 * slot] & ~3u, to = at + (out.fetch[2 * slot + 1] & 0x3fffffcu);
            if (pending_covers(at, to))
                for (const auto &p : slims()) reads_exports |= p.exported && at < p.end && to > p.begin;
            return !reads_exports;
        });
    const auto part_of = [&](u32 slot, u32 &address, u32 &bytes) { // of its buffer, what the draw reaches: the words left out before it
        const u32 d0 = out.fetch[2 * slot], d1 = out.fetch[2 * slot + 1];
        const u64 words = (d1 >> 2) & 0xffffff;
        const bool part = !(whole[slot / 32] >> slot % 32 & 1);
        const u64 a = part ? std::min(first[slot], words) : 0, b = part ? std::min(end[slot], words) : words;
        address = (d0 & ~3u) + static_cast<u32>(4 * a), bytes = static_cast<u32>(4 * (b > a ? b - a : 0));
        return static_cast<u32>(a);
    };
    const auto seed_of = [](u32 bytes) { return XXH3_64bits(&bytes, sizeof bytes) ^ 0x5645525445584255ull; }; // "VERTEXBU"
    if (held_textures && std::popcount(used[0]) + std::popcount(used[1]) + std::popcount(used[2]) > 1)
        each([&](u32 slot) {
            u32 address, bytes;
            part_of(slot, address, bytes);
            region_ahead(*held_textures, address, bytes, seed_of(bytes));
            return true;
        });
    return each([&](u32 slot) {
        const u32 d0 = out.fetch[2 * slot];
        if ((d0 & 3) != 3) return fail(why, why_size, "a vertex fetch constant not of the vertex type", d0);
        u32 address, bytes;
        const u32 left_out = part_of(slot, address, bytes);
        out.vertex_slots[slot / 32] |= 1u << slot % 32;
        out.vertex_skip[slot] = left_out;
        if (overlaps_pending(address, bytes)) {
            // A memory export's: where one copy of the renderer's holds all of it, read there.
            if (out.what == render_command::kind::memory_export && gpu_memory_on() && in_one_copy(address, bytes)) {
                out.vertex_bytes[slot] = bytes;
                out.rare_to_set().export_streams.emplace_back(slot, address);
                return true;
            }
            if (note_export_reads(address, bytes, static_cast<i32>(slot), out)) {
                out.vertex_bytes[slot] = bytes;
                if (!copy_memory(ram, ram_size, address, bytes, out, out.vertices[slot], "a vertex buffer", why, why_size)) return false;
                return true;
            }
            out.needs_settle = true;
            out.needs_settle_why = "a vertex buffer in a pending resolve";
            out.needs_settle_begin = address, out.needs_settle_end = address + bytes;
            return false;
        }
        out.vertex_bytes[slot] = bytes;
        // Kept by the renderer (texture_index's held_buffers): copied only where it lacks them.
        if (texture_index *idx = held_textures; idx && bytes && !reads_exports) {
            if (u64{address} + bytes > ram_size) return fail(why, why_size, "a vertex buffer outside RAM", address);
            texture_index::recent_key *region = nullptr;
            const u64 key = kept_region_key(*idx, idx->buffer_run, ram, ram_size, address, bytes,
                                            seed_of(bytes), "a vertex buffer", idx->buffers_kept, idx->buffers_hashed, &region);
            if (auto *const have = idx->held_of(idx->held_buffers, key, region)) {
                out.vertex_keys[slot] = key;
                idx->touch_buffer(*have);
                return true;
            }
            if (!copy_memory(ram, ram_size, address, bytes, out, out.vertices[slot], "a vertex buffer", why, why_size)) return false;
            // First seen: copied, not kept (most never come back).
            if (!seen_before(*idx, key)) return true;
            out.vertex_keys[slot] = key;
            hold_buffer(*idx, key, bytes);
            return true;
        }
        if (!copy_memory(ram, ram_size, address, bytes, out, out.vertices[slot], "a vertex buffer", why, why_size))
            return false;
        return true;
    }) || out.needs_settle; // (stopped there to be captured again)
}

// The draw being captured: the register file and its indices' base and size (capture's, for capture_draw).
const u32 *capture_file = nullptr;
u32 capture_dma_base = 0, capture_dma_size = 0;

// Whether no sample of any pixel lies within 1/16 of a pixel of an upright edge at `at`.
bool clear_of_samples(const render_command &out, float at) {
    const float centre = out.reg(CTX::PA_SU_VTX_CNTL) & 1 ? 0.5f : 0.0f, reach = (out.reg(CTX::RB_SURFACE_INFO) >> 16) & 3 ? 0.375f : 0.0f;
    for (const float r : {-reach, reach})
        if (std::ceil(at - centre + r - 0.0625f) != std::ceil(at - centre + r + 0.0625f)) return false;
    return true;
}

// A corner of a rectangle in clip space (W 1) on the screen, off the rasteriser's 1/16-pixel steps or outside the clip volume:
// taken where no sample lies near its edge. A game whose pixels have their centres at whole numbers (PA_SU_VTX_CNTL bit 0)
// draws its full-screen passes half a pixel up and to the left, edges between the pixels: -0.5 to 639.5. The renderer moves
// such a draw by the half pixel, so its own clip volume holds the corner. No sample within 1/16 of the edge: neither the snap to
// the grid nor a last bit's difference in the GPU's sums moves the edge across one. (Not on a coarser grid: QUANT_MODE 1-4.)
bool between_samples(const render_command &out, float at, float scale, float offset) {
    const u32 grid = (out.reg(CTX::PA_SU_VTX_CNTL) >> 3) & 7;
    if (grid >= 1 && grid <= 4) return false;
    const bool half = !(out.reg(CTX::PA_SU_VTX_CNTL) & 1);
    const float lo = offset - std::fabs(scale), hi = offset + std::fabs(scale), moved = half ? at + 0.5f : at;
    if (lo != std::floor(lo) || hi != std::floor(hi) || !(moved >= lo - 0.0625f && moved <= hi + 0.0625f)) return false;
    return clear_of_samples(out, at);
}

// A list of 2 to 64 rectangles that may write every pixel it reaches: no colour masked or blended, no depth compared. (Only
// such a one is looked at: its corners are made on the CPU.)
bool rectangle_columns(const render_command &out) {
    const u32 n = out.initiator >> 16, depth = out.reg(CTX::RB_DEPTHCONTROL);
    return (out.initiator & 0x3f) == 8 && n >= 6 && n <= 192 && n % 3 == 0 && (!(depth & 2) || ((depth >> 4) & 7) == 7) && (out.reg(CTX::RB_MODECONTROL) & 7) == 4 &&
           (out.reg(CTX::RB_COLOR_MASK) & 0xf) == 0xf && (out.reg(CTX::blend_control(0)) & 0x1fff1fff) == 0x00010001;
}

// A single rectangle in clip space whose vertex shader makes its position by arithmetic (from the vertex's index and
// constants: a game's own full-screen passes without a vertex buffer): the shader run on the CPU for its three vertices
// (xenos_export.h), where the position is made by operations a CPU and a GPU give the same result for (sums, products,
// comparisons, picks, rounding to whole numbers; no division, root, power or dot product) from constants, fetched vertex
// data and the index alone: nothing a texture fetch brings in, no predicate, loop or relative address. Only a rectangle
// whose corners are the viewport's own (x and y each -1 or 1, W 1, z within 0 to 1), or within a pixel of them and between the
// samples (between_samples): a last bit's difference in the GPU's sums moves no edge across a sample.
// Or several side by side (rectangle_columns) that make one such rectangle: a depth put back into EDRAM as a colour is drawn
// as columns 40 pixels wide, each EDRAM tile's halves being the other way round for depth. Their outer edges as a single
// one's. An inner edge is two rectangles' own, and may lie on samples: on the 1/16-pixel grid (PA_SU_VTX_CNTL's), to which every vertex is snapped
// (xenos_vertex_main.glsl's xenos_window), both come to one point, or to two with no sample between them, whatever the last bit
// of each one's sum on the GPU. Off the grid it must be clear of the samples.
bool computed_positions(const shader &s, u64 met, const render_command &out, const u8 *ram, u64 ram_size, std::vector<float> &xs, std::vector<float> &ys) {
    static const bool off = test_env("XBOX360_COVER_RUN") && test_env("XBOX360_COVER_RUN")[0] == '0';
    const u32 vte = out.reg(CTX::PA_CL_VTE_CNTL);
    const u32 vertices_n = out.initiator >> 16;
    if (off || !capture_file || !s.parsed || s.program.pixel || (vte & 0x100) || (vte & 0xf) != 0xf || (out.initiator & 0x3f) != 8 ||
        (vertices_n != 3 && !rectangle_columns(out)) || out.indices >= 0 || out.index_key)
        return false;
    const auto &steps = s.program.steps;
    // What the position rests on, from the program's end back: each register's lanes, and the previous scalar result.
    std::array<u8, 128> needed{};
    bool ps_needed = false, exported = false;
    const auto vector_exact = [](u32 op) { return op <= UCODE::V_CND_GT; };
    const auto scalar_exact = [](u32 op) { return op == 0 || op == 2 || (op >= 5 && op <= 13) || op == 25 || (op >= 42 && op <= 47); };
    const auto take = [&](const UCODE::alu::source &src, u8 lanes) {
        if (!src.temporary) return !src.relative && !src.loop_relative;
        if (src.index >= needed.size()) return false;
        needed[src.index] |= lanes;
        return true;
    };
    for (size_t i = steps.size(); i-- > 0;) {
        const auto &st = steps[i];
        if (!UCODE::runs(st, met)) continue;
        if (st.predicated || st.saved) return false;
        switch (st.what) {
            case UCODE::step::kind::export_end: break;
            case UCODE::step::kind::texture_fetch: {
                u8 written = 0;
                for (u32 l = 0; l < 4; ++l) written |= st.tfetch.dst_swizzle[l] != UCODE::KEEP ? 1u << l : 0u;
                if (st.tfetch.dst_reg >= needed.size() || (needed[st.tfetch.dst_reg] & written)) return false;
            } break;
            case UCODE::step::kind::vertex_fetch: {
                u8 written = 0;
                for (u32 l = 0; l < 4; ++l) written |= st.vfetch.dst_swizzle[l] != UCODE::KEEP ? 1u << l : 0u;
                if (st.vfetch.dst_reg >= needed.size() || st.vfetch.src_reg >= needed.size()) return false;
                if (needed[st.vfetch.dst_reg] & written) {
                    needed[st.vfetch.dst_reg] &= static_cast<u8>(~written);
                    needed[st.vfetch.src_reg] |= static_cast<u8>(1u << (st.vfetch.src_component & 3));
                }
            } break;
            case UCODE::step::kind::alu: {
                const auto &a = st.op;
                if (UCODE::sets_address(a.vector_op, a.scalar_op)) return false;
                bool vector_used = false, scalar_used = false;
                // (An export's component in both masks is the constant 1, neither operation's: Far Cry 3's full-screen passes
                // give their W so.)
                const u8 scalar_lanes = static_cast<u8>(a.scalar_mask & 0xf & (a.exporting ? ~a.vector_mask : ~0u)),
                         vector_lanes = static_cast<u8>(a.vector_mask & 0xf & ~a.scalar_mask);
                if (a.exporting) {
                    if (a.vector_dest == 63) return false; // a point size
                    if (a.vector_dest == 62) vector_used = vector_lanes != 0, scalar_used = scalar_lanes != 0, exported = true;
                } else {
                    if (a.vector_dest >= needed.size() || a.scalar_dest >= needed.size()) return false;
                    vector_used = (needed[a.vector_dest] & vector_lanes) != 0, scalar_used = (needed[a.scalar_dest] & scalar_lanes) != 0;
                    needed[a.vector_dest] &= static_cast<u8>(~vector_lanes);
                    needed[a.scalar_dest] &= static_cast<u8>(~scalar_lanes);
                }
                if (a.scalar_op == UCODE::S_RETAIN_PREV) {
                    ps_needed = ps_needed || scalar_used; // the previous scalar result, as it is
                } else if (scalar_used || ps_needed) {
                    if (!scalar_exact(a.scalar_op)) return false;
                    ps_needed = false;
                    const int operands = UCODE::scalar_operands(a.scalar_op);
                    if (operands < 0 || (operands >= 1 && !take(a.scalar_a, static_cast<u8>(1u << (a.scalar_a.component & 3)))) ||
                        (operands >= 2 && !take(a.scalar_b, static_cast<u8>(1u << (a.scalar_b.component & 3)))))
                        return false;
                }
                if (vector_used) {
                    if (!vector_exact(a.vector_op)) return false;
                    const u32 sources = UCODE::vector_sources(a.vector_op);
                    if (!sources) return false;
                    for (u32 k = 0; k < sources; ++k) {
                        u8 lanes = 0;
                        for (u32 l = 0; l < 4; ++l) lanes |= static_cast<u8>(1u << (a.src[k].swizzle[l] & 3));
                        if (!take(a.src[k], lanes)) return false;
                    }
                }
            } break;
            default: return false; // loops, saved predicates
        }
    }
    if (!exported || ps_needed) return false;
    export_run er;
    er.vs = &s.program;
    er.met = met;
    er.file = capture_file;
    er.ram = const_cast<u8 *>(ram); // a probe writes nothing
    er.ram_size = ram_size;
    er.initiator = out.initiator;
    er.dma_base = capture_dma_base;
    er.dma_size = capture_dma_size;
    std::vector<std::array<float, 4>> positions;
    er.probe = &positions;
    er.probe_most = vertices_n;
    er.no_textures = true;
    std::vector<std::pair<u32, u32>> written;
    u64 vertices = 0;
    char failed[160] = {};
    if (!run_memory_exports(er, written, vertices, failed, sizeof failed) || positions.size() != vertices_n) return false;
    const float x_scale = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE)), x_offset = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 1));
    const float y_scale = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 2)), y_offset = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 3));
    if (vertices_n != 3) {
        // The columns as one rectangle's three corners.
        std::vector<std::pair<float, float>> spans;
        float top = 0.0f, bottom = 0.0f;
        for (size_t i = 0; i < positions.size(); i += 3) {
            const auto &a = positions[i], &b = positions[i + 1], &c = positions[i + 2];
            for (const auto *p : {&a, &b, &c})
                if (!((*p)[2] == positions[0][2] && (*p)[3] == 1.0f)) return false;
            const auto right_angle = [](const auto &k, const auto &l, const auto &m) {
                return (k[0] == l[0] && k[1] == m[1]) || (k[0] == m[0] && k[1] == l[1]);
            };
            if (!right_angle(a, b, c) && !right_angle(b, a, c) && !right_angle(c, a, b)) return false;
            const auto [x0, x1] = std::minmax({a[0], b[0], c[0]});
            const auto [y0, y1] = std::minmax({a[1], b[1], c[1]});
            if (!(x0 < x1 && y0 < y1) || (i && (y0 != top || y1 != bottom))) return false;
            top = y0, bottom = y1;
            spans.emplace_back(x0, x1);
        }
        std::sort(spans.begin(), spans.end());
        const u32 grid = (out.reg(CTX::PA_SU_VTX_CNTL) >> 3) & 7; // QUANT_MODE: 1/16 pixel, 1/8 to 1; 5-7 finer
        const float steps = grid <= 4 ? static_cast<float>(16u >> grid) : 16.0f;
        for (size_t i = 1; i < spans.size(); ++i) {
            const float edge = spans[i].first * x_scale + x_offset;
            const bool on_grid = edge * steps == std::floor(edge * steps);
            if (spans[i].first != spans[i - 1].second || (!on_grid && (steps != 16.0f || !clear_of_samples(out, edge)))) return false;
        }
        const float z = positions[0][2];
        positions = {{spans.front().first, top, z, 1.0f}, {spans.back().second, top, z, 1.0f}, {spans.front().first, bottom, z, 1.0f}};
    }
    for (const auto &p : positions) {
        if (!(p[2] >= 0.0f && p[2] <= 1.0f && p[3] == 1.0f)) return false;
        const float sx = p[0] * x_scale, sy = p[1] * y_scale;
        const float x = sx + x_offset, y = sy + y_offset;
        if (!(x > -16384.0f && x < 16384.0f && y > -16384.0f && y < 16384.0f)) return false;
        const auto own = [](float v, float at) { return (v == -1.0f || v == 1.0f) && at * 16.0f == std::floor(at * 16.0f); };
        const auto near_own = [&](float v, float at, float scale, float offset) {
            return std::fabs(std::fabs(v * scale) - std::fabs(scale)) <= 1.0f && between_samples(out, at, scale, offset);
        };
        if (!(own(p[0], x) || near_own(p[0], x, x_scale, x_offset)) || !(own(p[1], y) || near_own(p[1], y, y_scale, y_offset))) return false;
        xs.push_back(x);
        ys.push_back(y);
    }
    return true;
}

// The screen positions of a draw with no viewport transform (PA_CL_VTE_CNTL: not divided by W), where its vertex shader
// hands on x and y as it fetched them. False where it does not, or where they cannot be read.
// `clip_space`: a single rectangle's whose positions are divided by W and go through the viewport's scale and offset
// (a game's own full-screen passes), where the shader hands on a fetched x, y and z with a W of 1: their screen
// positions by that transform. Only those the clip volume holds whole (x and y within -1 to 1, z within 0 to 1:
// nothing clipped away under either convention for z) and that fall on the rasteriser's 1/16-pixel steps (none
// rounded onto another pixel's side), or that lie between the samples (between_samples).
bool fetched_positions(const shader &s, u64 met, const render_command &out, const u8 *ram, u64 ram_size, std::vector<float> &xs, std::vector<float> &ys,
                       bool &clip_space) {
    const u32 vte = out.reg(CTX::PA_CL_VTE_CNTL);
    const u32 prim = out.initiator & 0x3f;
    clip_space = !(vte & 0x100);
    if (clip_space ? (vte & 0xf) != 0xf || prim != 8 || (out.initiator >> 16) != 3 : (vte & 0x3f) != 0) return false; // (columns: computed_positions)
    if (prim == 1 || !s.parsed || !fetches_by_vertex_index(s.program, met)) return false;
    const auto &steps = s.program.steps;
    size_t at = steps.size();
    for (size_t i = 0; i < steps.size(); ++i) {
        const auto &st = steps[i];
        if (st.what == UCODE::step::kind::loop_start) return false;
        if (st.what != UCODE::step::kind::alu || !st.op.exporting || !UCODE::runs(st, met)) continue;
        if (st.op.vector_dest == 63) return false; // a point size
        if (st.op.vector_dest != 62) continue;
        if (at != steps.size()) return false;
        at = i;
    }
    if (at == steps.size()) return false;
    const auto &a = steps[at].op;
    const auto &p = a.src[0], &q = a.src[1];
    if (a.vector_op != UCODE::V_MAX || (a.vector_mask & 3) != 3 || (a.scalar_mask & 3) || a.vector_clamp || !p.temporary || !q.temporary ||
        p.index != q.index || p.negate || q.negate || p.absolute || q.absolute || p.relative || q.relative || p.swizzle[0] != 0 ||
        p.swizzle[1] != 1 || q.swizzle[0] != 0 || q.swizzle[1] != 1)
        return false;
    // (Clip space: z and W handed on too.)
    if (clip_space && ((a.vector_mask & 0xc) != 0xc || (a.scalar_mask & 0xc) || p.swizzle[2] != 2 || p.swizzle[3] != 3 || q.swizzle[2] != 2 || q.swizzle[3] != 3)) return false;
    // The fetch that last set its x and y, and nothing else setting them before the export.
    const u32 reg = p.index;
    const u32 lanes = clip_space ? 0xf : 3;
    const UCODE::vertex_fetch *f = nullptr;
    for (size_t i = 0; i < at; ++i) {
        const auto &st = steps[i];
        if (!UCODE::runs(st, met)) continue;
        if (st.what == UCODE::step::kind::vertex_fetch && st.vfetch.dst_reg == reg) {
            const auto &v = st.vfetch;
            if (v.dst_swizzle[0] == UCODE::KEEP && v.dst_swizzle[1] == UCODE::KEEP) {
                if (clip_space && (v.dst_swizzle[2] != UCODE::KEEP || v.dst_swizzle[3] != UCODE::KEEP)) return false;
                continue;
            }
            if (v.dst_swizzle[0] != 0 || v.dst_swizzle[1] != 1 || st.predicated || st.saved) return false;
            // (Clip space: its z fetched with them, its W the constant 1.)
            if (clip_space && (v.dst_swizzle[2] != 2 || v.dst_swizzle[3] != UCODE::ONE)) return false;
            f = &v;
        } else if (st.what == UCODE::step::kind::texture_fetch && st.tfetch.dst_reg == reg) {
            if (st.tfetch.dst_swizzle[0] != UCODE::KEEP || st.tfetch.dst_swizzle[1] != UCODE::KEEP) return false;
            if (clip_space && (st.tfetch.dst_swizzle[2] != UCODE::KEEP || st.tfetch.dst_swizzle[3] != UCODE::KEEP)) return false;
        } else if (st.what == UCODE::step::kind::alu && !st.op.exporting) {
            if ((st.op.vector_dest == reg && (st.op.vector_mask & lanes)) || (st.op.scalar_dest == reg && (st.op.scalar_mask & lanes))) return false;
        }
    }
    if (!f || (f->format != VF_32_32_FLOAT && f->format != VF_32_32_32_FLOAT && f->format != VF_32_32_32_32_FLOAT)) return false;
    if (clip_space && f->format == VF_32_32_FLOAT) return false;
    const i32 m = out.vertices[f->slot];
    u32 lo = 0, hi = 0;
    if ((m < 0 && !out.vertex_keys[f->slot]) || !index_range(out, lo, hi) || hi - lo > 65536) return false;
    // Rectangles (a list of three corners each) not generated in order: their fourth corner is not
    // among the vertices.
    if (prim == 8 && (out.indices >= 0 || out.index_key)) return false;
    // Its copy's bytes, or a kept buffer's as RAM holds them now (the bytes its key was made from).
    std::span<const u8> bytes;
    if (m >= 0) bytes = out.memory[static_cast<size_t>(m)].bytes;
    else {
        const u32 at = (out.fetch[2 * f->slot] & ~3u) + 4 * out.vertex_skip[f->slot], n = out.vertex_bytes[f->slot];
        if (u64{at} + n > ram_size) return false;
        bytes = std::span<const u8>(ram + at, n);
    }
    const u32 endian = out.fetch[2 * f->slot + 1] & 3, skip = out.vertex_skip[f->slot];
    xs.reserve(hi - lo + 1);
    ys.reserve(hi - lo + 1);
    const float x_scale = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE)), x_offset = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 1));
    const float y_scale = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 2)), y_offset = std::bit_cast<float>(out.reg(CTX::PA_CL_VPORT_XSCALE + 3));
    for (u64 v = lo; v <= hi; ++v) {
        const u64 w = v * f->stride + f->offset;
        if (w < skip || 4 * (w - skip) + (clip_space ? 12 : 8) > bytes.size()) return false;
        u32 xw, yw;
        std::memcpy(&xw, bytes.data() + 4 * (w - skip), 4);
        std::memcpy(&yw, bytes.data() + 4 * (w - skip) + 4, 4);
        float x = std::bit_cast<float>(swap(xw, endian)), y = std::bit_cast<float>(swap(yw, endian));
        if (clip_space) {
            u32 zw;
            std::memcpy(&zw, bytes.data() + 4 * (w - skip) + 8, 4);
            const float z = std::bit_cast<float>(swap(zw, endian));
            if (!(z >= 0.0f && z <= 1.0f)) return false;
            const bool x_within = x >= -1.0f && x <= 1.0f, y_within = y >= -1.0f && y <= 1.0f;
            const float sx = x * x_scale, sy = y * y_scale;
            x = sx + x_offset, y = sy + y_offset;
            if (!(x > -16384.0f && x < 16384.0f && y > -16384.0f && y < 16384.0f)) return false;
            if (!(x_within && x * 16.0f == std::floor(x * 16.0f)) && !between_samples(out, x, x_scale, x_offset)) return false;
            if (!(y_within && y * 16.0f == std::floor(y * 16.0f)) && !between_samples(out, y, y_scale, y_offset)) return false;
        }
        if (!(x > -16384.0f && x < 16384.0f && y > -16384.0f && y < 16384.0f)) return false;
        xs.push_back(x);
        ys.push_back(y);
    }
    return true;
}

// Either: the positions as fetched, else (a single rectangle in clip space) as the shader computes them.
bool screen_positions(const shader &s, u64 met, const render_command &out, const u8 *ram, u64 ram_size, std::vector<float> &xs, std::vector<float> &ys,
                      bool &clip_space) {
    if (fetched_positions(s, met, out, ram, ram_size, xs, ys, clip_space)) return true;
    xs.clear(), ys.clear();
    return clip_space && computed_positions(s, met, out, ram, ram_size, xs, ys);
}

// Its vertices moved by the window offset, where PA_SU_SC_MODE_CNTL says so.
void window_offset(const render_command &out, i32 &ox, i32 &oy) {
    ox = oy = 0;
    if ((out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 16) & 1) {
        const u32 off = out.reg(CTX::PA_SC_WINDOW_OFFSET);
        ox = static_cast<i32>(off << 17) >> 17;
        oy = static_cast<i32>(off << 1) >> 17;
    }
}

// A draw with no viewport transform (PA_CL_VTE_CNTL: screen-space positions, not divided by W)
// under Direct3D's unbounded window scissor (8192): the pixels its vertices reach, where the vertex
// shader passes a fetched 32-bit float position straight to its export (a max of one register with
// itself: Direct3D's screen-space quads). Its target, pass and EDRAM claim are bounded by it; the
// scissor alone had made BioShock Infinite's 128x128 targets 8192 rows tall, over every EDRAM tile.
// (Xenia estimates the same extent by running the vertex shader on the CPU.) False where it cannot
// say: the scissor bounds the draw then.
bool screen_extent(const render_command &out, const std::vector<float> &xs, const std::vector<float> &ys, u32 &x1, u32 &y1) {
    if (((out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR) >> 16) & 0x7fff) < 8192) return false;
    const u32 prim = out.initiator & 0x3f;
    float mx = 0.0f, my = 0.0f;
    for (size_t i = 0; i < xs.size(); ++i) mx = std::max(mx, xs[i]), my = std::max(my, ys[i]);
    // A rectangle's fourth corner: its diagonal's ends less the third corner (the diagonal the
    // longest of the three sides between them).
    if (prim == 8)
        for (size_t i = 0; i + 2 < xs.size(); i += 3) {
            const auto d = [&](size_t a, size_t b) { return (xs[i + a] - xs[i + b]) * (xs[i + a] - xs[i + b]) + (ys[i + a] - ys[i + b]) * (ys[i + a] - ys[i + b]); };
            const float d01 = d(0, 1), d12 = d(1, 2), d02 = d(0, 2);
            const size_t c = d12 >= d01 && d12 >= d02 ? 0 : d02 >= d01 ? 1 : 2; // the corner off the diagonal
            const size_t a = c == 0 ? 1 : 0, b = c == 2 ? 1 : 2;
            mx = std::max(mx, xs[i + a] + xs[i + b] - xs[i + c]), my = std::max(my, ys[i + a] + ys[i + b] - ys[i + c]);
        }
    i32 ox, oy;
    window_offset(out, ox, oy);
    // One past the last pixel a sample at most mx reaches: a pixel's samples lie within 0.375 of its
    // centre, whichever half-pixel convention, so none of pixel ceil(mx + 0.375) is covered. Tight,
    // not a pixel over: a 4x-MSAA surface's EDRAM rows are 8 pixels, so a rectangle to 359.5 taken
    // as reaching 361 claimed a tile row past the surface (Dishonored's 640x360 4x depth clear over
    // its 8:8:8:8 colour target's first row of tiles, whose bits then came back as a red bar).
    x1 = static_cast<u32>(std::clamp(static_cast<i32>(std::ceil(mx + 0.375f)) + ox, 1, 16384));
    y1 = static_cast<u32>(std::clamp(static_cast<i32>(std::ceil(my + 0.375f)) + oy, 1, 16384));
    return true;
}

// The pixels a draw of one upright rectangle covers whole (render_command::cover_x0): a rectangle list's three corners, two
// of its sides along the axes. A pixel's samples lie within 0.375 of its centre (a single-sampled one's at it; the wider
// bound for all), its centre at its number or half past it by PA_SU_VTX_CNTL bit 0.
void rectangle_cover(const std::vector<float> &xs, const std::vector<float> &ys, render_command &out, bool &exact) {
    exact = false;
    if ((out.initiator & 0x3f) != 8 || xs.size() != 3) return;
    const auto upright = [&](size_t corner, size_t a, size_t b) {
        return (xs[corner] == xs[a] && ys[corner] == ys[b]) || (xs[corner] == xs[b] && ys[corner] == ys[a]);
    };
    if (!upright(0, 1, 2) && !upright(1, 0, 2) && !upright(2, 0, 1)) return;
    const auto [x0, x1] = std::minmax_element(xs.begin(), xs.end());
    const auto [y0, y1] = std::minmax_element(ys.begin(), ys.end());
    const float centre = out.reg(CTX::PA_SU_VTX_CNTL) & 1 ? 0.5f : 0.0f;
    const u32 msaa = (out.reg(CTX::RB_SURFACE_INFO) >> 16) & 3;
    const float reach = msaa ? 0.375f : 0.0f;
    i32 ox, oy;
    window_offset(out, ox, oy);
    out.cover_x0 = static_cast<i32>(std::ceil(*x0 - centre + reach)) + ox, out.cover_y0 = static_cast<i32>(std::ceil(*y0 - centre + reach)) + oy;
    // (A sample on the right or bottom edge is not the rectangle's.)
    out.cover_x1 = static_cast<i32>(std::ceil(*x1 - centre - reach)) + ox, out.cover_y1 = static_cast<i32>(std::ceil(*y1 - centre - reach)) + oy;
    if (out.cover_x1 <= out.cover_x0 || out.cover_y1 <= out.cover_y0) out.cover_x0 = out.cover_y0 = out.cover_x1 = out.cover_y1 = 0;
    // (No pixel partly in it: every one a sample reaches has all of them in.)
    exact = out.cover_x1 > out.cover_x0 && std::ceil(*x0 - centre - reach) == std::ceil(*x0 - centre + reach) && std::ceil(*y0 - centre - reach) == std::ceil(*y0 - centre + reach) &&
            std::ceil(*x1 - centre - reach) == std::ceil(*x1 - centre + reach) && std::ceil(*y1 - centre - reach) == std::ceil(*y1 - centre + reach);
}

// The vertex fetch whose first `components` an export of the vertex shader's hands on as they are (a max of the register with
// itself, 32-bit floats, no other step writing it between); null where it is anything else. `what`: 62 the position, 0-15.
const UCODE::vertex_fetch *handed_on(const shader &s, u64 met, u32 what, u32 components) {
    const auto &steps = s.program.steps;
    const u32 mask = (1u << components) - 1;
    size_t at = steps.size();
    for (size_t i = 0; i < steps.size(); ++i) {
        const auto &st = steps[i];
        if (st.what == UCODE::step::kind::loop_start) return nullptr;
        if (st.what != UCODE::step::kind::alu || !st.op.exporting || !UCODE::runs(st, met) || st.op.vector_dest != what) continue;
        if (at != steps.size()) return nullptr;
        at = i;
    }
    if (at == steps.size()) return nullptr;
    const auto &a = steps[at].op;
    const auto &p = a.src[0], &q = a.src[1];
    if (a.vector_op != UCODE::V_MAX || (a.vector_mask & mask) != mask || (a.scalar_mask & mask) || a.vector_clamp || steps[at].predicated || steps[at].saved ||
        !p.temporary || !q.temporary || p.index != q.index || p.negate || q.negate || p.absolute || q.absolute || p.relative || q.relative)
        return nullptr;
    for (u32 k = 0; k < components; ++k)
        if (p.swizzle[k] != k || q.swizzle[k] != k) return nullptr;
    const u32 reg = p.index;
    const UCODE::vertex_fetch *f = nullptr;
    for (size_t i = 0; i < at; ++i) {
        const auto &st = steps[i];
        if (!UCODE::runs(st, met)) continue;
        if (st.what == UCODE::step::kind::vertex_fetch && st.vfetch.dst_reg == reg) {
            for (u32 k = 0; k < components; ++k)
                if (st.vfetch.dst_swizzle[k] != k) return nullptr;
            if (st.predicated || st.saved) return nullptr;
            f = &st.vfetch;
        } else if (st.what == UCODE::step::kind::texture_fetch && st.tfetch.dst_reg == reg) {
            return nullptr;
        } else if (st.what == UCODE::step::kind::alu && !st.op.exporting) {
            if ((st.op.vector_dest == reg && st.op.vector_mask) || (st.op.scalar_dest == reg && st.op.scalar_mask)) return nullptr;
        }
    }
    const u32 has = !f ? 0 : f->format == VF_32_32_32_32_FLOAT ? 4 : f->format == VF_32_32_32_FLOAT ? 3 : f->format == VF_32_32_FLOAT ? 2 : 0;
    return has >= components ? f : nullptr;
}

// Those components at the draw's three vertices, where they are the same at each. (screen_positions has found it a draw whose
// vertices are fetched by their index, not indexed.)
bool same_at_each(const render_command &out, const UCODE::vertex_fetch &f, u32 components, const u8 *ram, u64 ram_size, std::array<float, 4> &value) {
    const i32 m = out.vertices[f.slot];
    u32 lo = 0, hi = 0;
    if ((m < 0 && !out.vertex_keys[f.slot]) || !index_range(out, lo, hi) || hi - lo != 2) return false;
    std::span<const u8> bytes;
    if (m >= 0) bytes = out.memory[static_cast<size_t>(m)].bytes;
    else {
        const u32 at = (out.fetch[2 * f.slot] & ~3u) + 4 * out.vertex_skip[f.slot], n = out.vertex_bytes[f.slot];
        if (u64{at} + n > ram_size) return false;
        bytes = std::span<const u8>(ram + at, n);
    }
    const u32 endian = out.fetch[2 * f.slot + 1] & 3, skip = out.vertex_skip[f.slot];
    std::array<u32, 4> first{};
    for (u64 v = lo; v <= hi; ++v) {
        const u64 w = v * f.stride + f.offset;
        if (w < skip || 4 * (w - skip + components) > bytes.size()) return false;
        for (u32 k = 0; k < components; ++k) {
            u32 word;
            std::memcpy(&word, bytes.data() + 4 * (w - skip + k), 4);
            word = swap(word, endian);
            if (v == lo) first[k] = word;
            else if (first[k] != word) return false;
        }
    }
    for (u32 k = 0; k < components; ++k) value[k] = std::bit_cast<float>(first[k]);
    return true;
}

// render_command::flat, of a draw whose rectangle covers whole pixels alone.
void flat_rectangle(render_command &out, const u8 *ram, u64 ram_size) {
    std::array<float, 4> v{};
    if (const auto *f = handed_on(*out.vs, out.vs_met, 62, 3)) {
        // Its depth: the third component alone need be the same.
        UCODE::vertex_fetch z = *f;
        z.offset += 2;
        // Outside 0 to 1 it is brought to the nearer where nothing is clipped (Rise of the Tomb Raider's clears of its colour through
        // the depth: -3.7e-9).
        const bool unclipped = (out.reg(CTX::PA_CL_CLIP_CNTL) >> 16) & 1;
        if (same_at_each(out, z, 1, ram, ram_size, v) && ((v[0] >= 0.0f && v[0] <= 1.0f) || (unclipped && std::isfinite(v[0]))))
            out.flat |= render_command::FLAT_DEPTH, out.flat_z = std::clamp(v[0], 0.0f, 1.0f);
    }
    // Its colour: the pixel shader one step, an interpolator to its first output.
    const UCODE::step *only = nullptr;
    for (const auto &st : out.ps->program.steps) {
        if (!UCODE::runs(st, out.ps_met)) continue;
        if (st.what != UCODE::step::kind::alu) return;
        const auto &a = st.op;
        if (!a.exporting && !a.vector_mask && !a.scalar_mask && a.scalar_op == UCODE::S_RETAIN_PREV) continue; // a nop
        if (only) return;
        only = &st;
    }
    if (!only || !only->op.exporting || only->op.vector_dest != 0 || only->op.vector_mask != 0xf || only->op.scalar_mask || only->op.vector_clamp ||
        only->predicated || only->saved || only->op.vector_op != UCODE::V_MAX || only->op.scalar_op != UCODE::S_RETAIN_PREV)
        return;
    const auto &p = only->op.src[0], &q = only->op.src[1];
    const std::array<u8, 4> as_is{0, 1, 2, 3};
    if (!p.temporary || !q.temporary || p.index != q.index || p.negate || q.negate || p.absolute || q.absolute || p.relative || q.relative ||
        p.swizzle != as_is || q.swizzle != as_is || p.index > ((out.reg(CTX::SQ_PROGRAM_CNTL) >> 8) & 0x3f) || p.index > 15)
        return;
    // (The generated parameters may stand in that register.)
    if (((out.reg(CTX::SQ_PROGRAM_CNTL) >> 18) & 1) && ((out.reg(CTX::SQ_CONTEXT_MISC) >> 8) & 0xff) == p.index) return;
    if (const auto *f = handed_on(*out.vs, out.vs_met, p.index, 4); f && same_at_each(out, *f, 4, ram, ram_size, out.flat_color)) out.flat |= render_command::FLAT_COLOR;
}

long extent_draw = 0;
// XBOX360_TARGET_DUMP's draws counted from here (dump_draws_from: a dump's first draw, as its replay counts them).
long target_dump_base = 0;
// A constant a texture fetch that runs reads, a texture's in all but its type (UCODE::fetched_as_texture's type 0), typed
// as one in the command: capture, its debugging aids and the renderer take it as the texture it is.
void type_texture_constants(u32 *fetch, const std::shared_ptr<const shader> &s, const u32 *file) {
    if (!s || !s->parsed) return;
    const u64 met = s->met(file + UCODE::BOOL_BASE);
    for (const auto &t : s->texture_reads) {
        if (!shader::runs(t.guard, met)) continue;
        u32 *const c = fetch + 6 * t.slot;
        if ((c[0] & 3) != 0 || !UCODE::fetched_as_texture(c)) continue;
        c[0] |= 2;
        report_unmodelled("xenos draw", "a texture fetch's constant of type 0, a texture's in all else: taken as a texture (Mass "
                                        "Effect 3's films, in colour on the console; the chip's own rule has no source)", 0);
    }
}

// A texture's key: its bytes', by its layout's hash (`seed`), its mip levels' with them; of the regions `map` gives ranges in,
// those ranges' alone (what else lies there changes nothing it shows).
static u64 texture_key(texture_index &idx, const u8 *ram, u64 ram_size, u32 address, u32 bytes, u64 seed, u32 mip_address, u32 mip_bytes, u32 mip_count,
                       const texel_map *map) {
    const auto part = [&](u32 at, u32 n, u64 part_seed, const std::vector<byte_range> *only) {
        return kept_region_key(idx, idx.run, ram, ram_size, at, n, only ? part_seed ^ map->salt : part_seed, "a texture", idx.log_kept, idx.hashed, nullptr, only);
    };
    u64 key = part(address, bytes, seed, map && !map->base.empty() ? &map->base : nullptr);
    if (!mip_count) return key;
    const u32 whole = map && !map->mips.empty() ? map->mips_from : mip_bytes;
    u64 mips = whole ? part(mip_address, whole, seed + 1, nullptr) : 0;
    if (whole < mip_bytes) mips = std::rotl(mips, 17) ^ part(mip_address + whole, mip_bytes - whole, seed + 2, &map->mips);
    return key ^ (mips * 0xC2B2AE3D27D4EB4Full + mip_count);
}

// A fetch constant whose texture was found to be the renderer's picture of a resolve, or its copy's bytes, while the pending
// resolves stand as they were (pending_list's version) and the CPU has taken back no page of it: a scene's draws read the same few
// shadow maps by the thousand, and each had gone through all of what tells one (6% of the command processor's time in Red Dead
// Redemption's town).
struct pictured_texture {
    std::array<u32, 6> words{};
    u32 dimension{};
    u32 address{}, bytes{};
    u64 version{};
    u32 link{}, view{}, copy{}; // as render_command's texture_links, texture_link_view and texture_pending
};
static pictured_texture &pictured_at(const u32 *words, u32 dimension) {
    static std::array<pictured_texture, 256> all;
    return all[((words[1] ^ words[2] * 0x9E3779B1u ^ words[0] >> 22 ^ dimension) * 0x85EBCA77u) >> 24];
}

// The textures a shader's fetches read: 2D, 8, 8:8:8:8, DXT or 32-bit float, unsigned and normalised so far.
bool copy_textures(const shader &s, u64 met, const u8 *ram, u64 ram_size, render_command &out, char *why, size_t why_size) {
    // The index's epoch (0: none: no session of the write log, a dump noting what is read, XBOX360_TEXTURE_EPOCH=0).
    static const bool epochs = !recent_keys_off() && !(test_env("XBOX360_TEXTURE_EPOCH") && test_env("XBOX360_TEXTURE_EPOCH")[0] == '0');
    const auto epoch_now = [&]() -> u64 {
        if (!epochs || !held_textures || !jsm::g_ram_write_log.in_session() || g_reads || texture_census_now.load(std::memory_order_relaxed)) return 0;
        return held_textures->epoch_now(jsm::g_ram_write_log.changes(), unsettled_list ? unsettled_list->version_now() : 0);
    };
    u64 epoch = epoch_now();
    // The records its known textures' keys will be asked of (texture_key), all of them at once.
    if (held_textures && !held_textures->known.empty())
        for (const auto &t : s.texture_reads) {
            const u32 *const c = &out.fetch[6 * t.slot];
            const auto &known = held_textures->known_at(c, t.dimension);
            if (!known.bytes || known.map || (epoch && known.epoch == epoch) || __builtin_memcmp(known.words.data(), c, sizeof known.words)) continue;
            region_ahead(*held_textures, c[1] & ~0xfffu, known.bytes, known.seed);
            if (known.mip_count) region_ahead(*held_textures, c[5] & ~0xfffu, known.mip_bytes, known.seed + 1);
        }
    for (const auto &t : s.texture_reads) {
        if (!shader::runs(t.guard, met) || t.query >= 3) continue;
        const u32 slot = t.slot;
        const bool met_before = out.texture_slots >> slot & 1;
        out.texture_slots |= 1u << slot;
        if (met_before && (out.textures[slot] >= 0 || out.texture_links[slot] || out.texture_keys[slot] || out.texture_pending[slot])) continue;
        u32 *const c = &out.fetch[6 * slot];
        if ((c[0] & 3) != 2) {
            // A fetch from a slot whose constant is not a texture's (BioShock Infinite's first draws
            // after its logos: a vertex buffer's constant in the slot): the blank texture bound,
            // zeros, as what the chip fetches from such a constant has no source. The first one's
            // shader printed, to tell a fetch the program never reaches from one it does.
            static bool told = false;
            if (!told) {
                told = true;
                std::fprintf(stderr, "[xenos draw] a texture fetch from slot %u, whose constant is not a texture's (%08x %08x): the %s shader (%zu words):",
                             slot, c[0], c[1], s.pixel ? "pixel" : "vertex", s.words.size());
                for (size_t i = 0; i < s.words.size(); ++i) std::fprintf(stderr, "%s%08x", i % 12 ? " " : "\n[xenos draw]   ", s.words[i]);
                std::fprintf(stderr, "\n");
            }
            report_unmodelled("xenos draw", "a texture fetch from a fetch constant not of the texture type: the blank texture (zeros; what the chip fetches has no source)", c[0] & 3);
            continue;
        }
        // Known by its constant, its bytes RAM's as they were then, and held.
        texture_index::known_texture *const known = held_textures ? &held_textures->known_at(c, t.dimension) : nullptr;
        if (known && known->bytes && known->dimension == t.dimension && !__builtin_memcmp(known->words.data(), c, sizeof known->words) &&
            !texture_census_now.load(std::memory_order_relaxed)) {
            ++held_textures->known_asked;
            if (epoch && known->epoch == epoch && epoch == held_textures->epoch) {
                ++held_textures->known_stood;
                out.texture_keys[slot] = known->held->key;
                known->held->used = ++held_textures->use;
                continue;
            }
            const u32 address = c[1] & ~0xfffu, mip_address = c[5] & ~0xfffu;
            if (!overlaps_pending(address, known->bytes) && !(known->mip_count && overlaps_pending(mip_address, known->mip_bytes))) {
                texture_index &idx = *held_textures;
                if (!epoch || epoch != idx.epoch) epoch = epoch_now(); // (before the log is asked)
                const u64 asked = idx.key_calls, stood = idx.key_recent;
                const u64 key = texture_key(idx, ram, ram_size, address, known->bytes, known->seed, mip_address, known->mip_bytes, known->mip_count,
                                            known->map ? &idx.texel_maps[known->map - 1] : nullptr);
                if (!(known->held && known->held->key == key)) known->held = idx.held.find(key);
                if (known->held) {
                    out.texture_keys[slot] = key;
                    known->held->used = ++idx.use;
                    // (Every region's key vouched for by the log since `epoch` was read: not one hashed just now.)
                    known->epoch = idx.key_calls - asked == idx.key_recent - stood ? epoch : 0;
                    continue;
                }
            }
        }
        // XBOX360_KNOWN_PICTURES=0 (a test switch): each asked anew.
        static const bool known_pictures = !(test_env("XBOX360_KNOWN_PICTURES") && test_env("XBOX360_KNOWN_PICTURES")[0] == '0');
        pictured_texture *const picture = known_pictures && unsettled_list && !texture_census_now.load(std::memory_order_relaxed) ? &pictured_at(c, t.dimension) : nullptr;
        if (picture && picture->version == unsettled_list->version_now() && picture->dimension == t.dimension &&
            !__builtin_memcmp(picture->words.data(), c, sizeof picture->words) && !partly_taken(picture->address, picture->bytes)) {
            out.texture_links[slot] = picture->link, out.texture_link_view[slot] = picture->view, out.texture_pending[slot] = picture->copy;
            continue;
        }
        const std::array<u32, 6> asked{c[0], c[1], c[2], c[3], c[4], c[5]}; // (a 1D texture's are rewritten below)
        const auto pictured = [&](u32 address, u32 bytes) {
            if (picture) *picture = {asked, t.dimension, address, bytes, unsettled_list->version_now(), out.texture_links[slot], out.texture_link_view[slot], out.texture_pending[slot]};
        };
        if ((c[0] >> 2) & 0xff) {
            if (!texture_float_texels(c[1] & 0x3f) && !texture_float_vector(c[1] & 0x3f) && !texture_normalised(c[1] & 0x3f))
                report_unmodelled("xenos draw", "a texture's signed, biased or gamma components: from its 8-bit unsigned texels after "
                                            "filtering (gamma by Xenos's piecewise-linear curve; signed DXN's endpoints interpolated as unsigned)", (c[0] >> 2) & 0xff);
        }
        const u32 format = c[1] & 0x3f;
        if (format != TF_8_8_8_8 && format != TF_8 && format != TF_8_8 && !texture_as16(format) && !texture_packed16(format) && !texture_float_texels(format) && !texture_float_vector(format) &&
            !texture_normalised(format) && !texture_compressed(format))
            return fail(why, why_size, "a texture's format", format);
        if (texture_depth(format))
            report_unmodelled("xenos draw", "a depth texture (24:8): its depth as one red float, the stencil not read", format);
        if (texture_half_expand(format))
            report_unmodelled("xenos draw", "a 16-bit _EXPAND texture: its texels as halves, as 16:16 or 16:16:16:16 float (Xenia's host formats; "
                                            "what the expansion changes in filtering has no source)", format);
        // A normalised format's integer number format (Far Cry 3's): its stored values unscaled, by sign.
        if ((c[3] & 1) && texture_normalised(format))
            report_unmodelled("xenos draw", "a 16-bit or packed texture's integer number format: its stored values as floats, filtered as those", c[3]);
        if (texture_normalised(format) && ((c[0] >> 2) & 0xff) && (((c[0] >> 2) & 0xaa) & (((c[0] >> 2) & 0x55) << 1)))
            report_unmodelled("xenos draw", "a 16-bit or 2:10:10:10 texture's gamma components: read as unsigned", c[0]);
        if ((c[3] & 1) && !texture_float_texels(format) && !texture_float_vector(format))
            report_unmodelled("xenos draw", "a texture's integer number format: its 8-bit components' stored values (xenos_texel_signs)");
        // The exponent adjust (dword 3 bits 13-18, signed): what is fetched times 2^n, by the shader
        // (xenos_texel_signs) where the renderer's decode has not applied it. A float format's too
        // (inferred: whether the chip scales floats has no source).
        if (((c[3] >> 13) & 0x3f) && (texture_float_texels(format) || texture_float_vector(format)))
            report_unmodelled("xenos draw", "a float texture's exponent adjust: its values times 2^n as the others' (inferred)", c[3]);
        // The fetch constant's own swizzle (dword 3 bits 1-12, three bits a component: 0-3 X-W, 4 zero,
        // 5 one; Xenia's TextureSwizzle) maps Direct3D's formats (A8, L8, the ARGB orders) onto the
        // texels: applied by the renderer's views (xenos_renderer::swizzled_view).
        // 2D, or a cube map (its six faces one after another: face_stride).
        // A 1D texture (its width dword 2 bits 0-23; Fable II's): rewritten in the captured constant as
        // a 2D one a row tall, the renderer's alike (the shader's 1D fetches sample its row's middle).
        if (((c[5] >> 9) & 3) == 0) {
            const u32 width = (c[2] & 0xffffff) + 1;
            if (width > 8192) return fail(why, why_size, "a 1D texture wider than 8,192 texels", c[2]);
            c[2] = (c[2] & ~0x3ffffffu) | (width - 1);
            c[5] = (c[5] & ~(3u << 9)) | (1u << 9);
        }
        const u32 dimension = (c[5] >> 9) & 3;
        // A stacked texture (a 2D array, dword 1 bit 10): its layers 2D surfaces one after another from
        // 4 KB boundaries, as a cube's faces; fetched as a 3D texture (tfetch3D), its W the layer,
        // normalised as a 3D texture's, filtered between layers by the volume filters (Xenia's
        // notes). BioShock Infinite's colour grading: 16 layers of 16x16, each resolved from a 16x16
        // block of one 512x16 target.
        const bool stacked = dimension == 1 && ((c[1] >> 10) & 1);
        if (stacked && t.dimension != 2) return fail(why, why_size, "a stacked texture fetched other than as 3D", c[1]);
        if ((dimension == 2 || stacked) && (c[4] & 1) != ((c[4] >> 1) & 1))
            report_unmodelled("xenos draw", "a 3D or stacked texture's volume filters, magnifying and minifying, differing: "
                                            "between layers by the minifying one", c[4]);
        // Clamp modes (Xenia's ClampMode): 0-2 and 6 (clamp to border, its colour dword 5 bits 0-1) the
        // host's own; 3 and 5 (mirror clamp to edge, to half way) as mirrored repeat, 4 (clamp to half
        // way) as clamp to edge, 7 (mirror clamp to border) as clamp to border (reported).
        for (u32 clamp : {(c[0] >> 10) & 7, (c[0] >> 13) & 7, dimension == 2 ? (c[0] >> 16) & 7 : 0})
            if (clamp == 3 || clamp == 4 || clamp == 5 || clamp == 7)
                report_unmodelled("xenos draw", "a texture's clamp mode the host lacks (mirror clamp, half way): the nearest host mode", clamp);
        if (((c[3] >> 19) & 3) > 1 || ((c[3] >> 21) & 3) > 1) return fail(why, why_size, "a texture's filters other than point and linear", c[3]);
        const u32 address = c[1] & ~0xfffu, pitch = ((c[0] >> 22) & 0x1ff) * 32;
        // A 3D texture's size: 11, 11 and 10 bits (width, height, depth); 2D and cube: 13 and 13.
        const u32 width = dimension == 2 ? (c[2] & 0x7ff) + 1 : (c[2] & 0x1fff) + 1;
        const u32 height = dimension == 2 ? ((c[2] >> 11) & 0x7ff) + 1 : ((c[2] >> 13) & 0x1fff) + 1;
        const u32 depth = dimension == 2 ? ((c[2] >> 22) & 0x3ff) + 1 : stacked ? ((c[2] >> 26) & 0x3f) + 1 : 1;
        if (!pitch || width > pitch) return fail(why, why_size, "a texture wider than its pitch", c[0]);
        const bool tiled = c[0] >> 31;
        // A small texture with a packed tail (its smaller side 16 texels or less): its base at its place
        // in the tail (xenos_texture.h packed_place), the rows above it copied too.
        u32 base_x = 0, base_y = 0;
        if ((dimension == 1 || dimension == 3) && ((c[5] >> 11) & 1) && packed_place(width, height, 0, texture_compressed(format) ? 4 : 1, base_x, base_y)) {
            report_unmodelled("xenos draw", "a texture with packed mips small enough to sit in its tail: its base at its place there, "
                                            "its other levels not read (the base's own surface)");
        }
        const u32 face = surface_bytes(format, pitch, height + base_y, tiled);
        // A 3D texture: copied as its slices rounded up to four, each a 2D surface (the XDK's 3D tiling
        // groups slices by four), so the copy spans it whatever its true layout; the renderer reads
        // each slice as a 2D surface, which the 3D tiling is not.
        // A tiled 3D texture of 32-bit texels and slices up to 32x32: the renderer reads it by the 3D layout
        // (xenos_tiling.h tiled_offset_3d_32); its copy, slices rounded up to four at 4 KB each, spans it.
        if (dimension == 2 && tiled && !(texel_bytes_log2(format) == 2 && !texture_compressed(format) && pitch == 32 && width <= 32 && height <= 32))
            report_unmodelled("xenos draw", "a tiled 3D texture of another shape than 32-bit texels in 32x32 slices: each slice read as a "
                                            "2D surface, one after another from 4 KB boundaries (its 3D tiling not known)", depth);
        const u32 slices = dimension == 3 ? 6 : dimension == 2 ? ((depth + 3) & ~3u) : depth;
        // A cube's faces, a stacked texture's layers and a linear 3D texture's slices a slice stride apart
        // (rows rounded to 32 blocks); a tiled 3D texture's slices from 4 KB boundaries (below).
        const u32 slice_gap = dimension == 2 ? volume_stride(format, pitch, height, tiled) : slice_stride(format, pitch, height, tiled);
        const u32 bytes = (slices - 1) * slice_gap + face;
        // XBOX360_RESOLVE_CENSUS: each texture its frames' draws read, and how (link: the resolve's
        // picture; pending: decoded from its GPU copy; overlay: RAM's bytes with the copy's over them;
        // settle: waited for; ram: no pending resolve overlaps it).
        const auto census = [&](const char *path) {
            if (!texture_census_now.load(std::memory_order_relaxed)) return;
            if (census_at == ~0u) {
                if (!census_dests.contains(address)) return;
                char token[64];
                std::snprintf(token, sizeof token, "%x:%c", address >> 12, path[0]);
                census_tokens.emplace_back(token);
                return;
            }
            if (census_at) {
                if (address != census_at) return;
                char token[64];
                std::snprintf(token, sizeof token, "%c%s%ux%u", path[0], width == 640 && height == 360 ? "" : "@", width, height);
                census_tokens.emplace_back(width == 640 && height == 360 ? std::string(1, path[0]) : std::string(token));
                return;
            }
            u32 serials = 0;
            u64 newest = 0;
            for (const auto &p : unsettled)
                if (u64{address} < p.end && u64{address} + bytes > p.begin) ++serials, newest = std::max(newest, p.serial);
            std::fprintf(stderr, "[xenos texture census] slot %u at %08x format %u %ux%u pitch %u%s endian %u bytes %08x: %s (%u pending over it, newest %llu)\n",
                         slot, address, format, width, height, pitch, tiled ? " tiled" : "", (c[1] >> 6) & 3, bytes, path, serials,
                         static_cast<unsigned long long>(newest));
        };
        bool pends = overlaps_pending(address, bytes);
        if (!pends) census("ram");
        // Its bytes in more than one place, the renderer's copies and RAM: put together there (render_command::gathered), nothing
        // copied back. (Where the copies were more than one, or the CPU had taken a page of them, the copies had gone into RAM
        // whole and begun again at the next resolve: Red Dead Redemption's shadow atlas, 16 MB some 450 times, one after another
        // for over 6 s, and the game took its GPU for hung.) XBOX360_GATHER=0 (a test switch): so still.
        static const bool gathers = !(test_env("XBOX360_GATHER") && test_env("XBOX360_GATHER")[0] == '0');
        static std::vector<std::pair<u32, u32>> parts;
        const auto gather = [&]() -> int { // 1: done, 0: it is RAM's alone, -1: not to be done so
            texture_index *const idx = held_textures;
            if (!gathers || !idx || !gpu_memory_on() || texture_gpu_kind(format) < 0 || u64{address} + bytes > ram_size ||
                !gather_parts(address, static_cast<u32>(bytes), parts)) return -1;
            if (parts.empty()) return 0;
            const u32 faces = slices, stride = faces > 1 ? slice_gap : 0;
            const u64 layout_words[3] = {u64{c[1] & 0xff} | u64{pitch} << 8 | u64{tiled} << 40 | u64{faces} << 41, u64{width} << 32 | height,
                                         stride | texture_decode_bits(c) << 32};
            const u64 seed = XXH3_64bits(layout_words, sizeof layout_words) ^ 0x676174686572ull;
            u64 key = kept_region_key(*idx, idx->run, ram, ram_size, address, static_cast<u32>(bytes), seed, "a gathered texture", idx->log_kept, idx->hashed);
            for (const auto &p : slims())
                if (u64{address} < p.end && u64{address} + bytes > p.begin) {
                    const u64 w[3] = {key, p.serial, u64{p.begin} << 32 | p.end};
                    key = XXH3_64bits(w, sizeof w);
                }
            key = XXH3_64bits_withSeed(parts.data(), parts.size() * sizeof parts[0], key) | 1;
            out.texture_keys[slot] = key;
            if (auto *const have = idx->held.find(key)) {
                have->used = ++idx->use;
                return 1;
            }
            note_read(address, static_cast<u32>(bytes));
            // (An address no other copy has: its bytes are not that range's.)
            memory_copy rest{address | 1, {}};
            u32 at = address;
            for (const auto &[from, to] : parts) rest.bytes.insert(rest.bytes.end(), ram + at, ram + from), at = to;
            rest.bytes.insert(rest.bytes.end(), ram + at, ram + address + bytes);
            out.textures[slot] = static_cast<i32>(out.memory.size());
            out.memory.push_back(std::move(rest));
            for (const auto &[from, to] : parts) out.gathered.push_back({slot, from, to});
            out.texture_pending[slot] = address + 1;
            out.texture_overlay_begin[slot] = address, out.texture_overlay_end[slot] = static_cast<u32>(address + bytes);
            hold_decoded(*idx, key, u64{width} * height * faces * host_texel_bytes(format));
            ++textures_gathered;
            return 1;
        };
        if (pends && partly_taken(address, static_cast<u32>(bytes))) {
            const int done = gather();
            if (done > 0) {
                census("gathered");
                continue;
            }
            if (!done) pends = false;
        }
        if (pends && partly_taken(address, bytes)) {
            // Some of its pages are RAM's, the rest the copy's: all in RAM first.
            census("partly taken");
            out.needs_settle = true;
            out.needs_settle_begin = address, out.needs_settle_end = static_cast<u32>(std::min<u64>(u64{address} + bytes, 0xffffffffu));
            out.needs_settle_why = "a texture some of whose pages the CPU took back";
            return true;
        }
        if (pends) {
            // A resolve's whole surface, read as it was written (8:8:8:8, 2D, tiled, the same pitch,
            // size and byte order, from its origin): the renderer's picture of it. Else the bytes,
            // once the resolves are in RAM.
            // A depth resolve's picture stands for a 24:8 texture of its bytes: 24:8 where the depth target is 24-bit
            // unsigned normalised, 24:8 float where it is 20e4 (the picture holds each texel as that format decodes it).
            // An 8:8:8:8 one is read at 16 bits a component too: the same values, each byte times 257 of 65535
            // (XBOX360_AS16_LINKS=0: those are decoded from the bytes). Not one whose bytes are not its picture's
            // (pending_surface::unlike): such a texture stays the bytes'.
            static const bool as16_links = !(test_env("XBOX360_AS16_LINKS") && test_env("XBOX360_AS16_LINKS")[0] == '0');
            const auto pictured_as = [&](const pending_surface &p) {
                if (p.depth) return format == (p.depth == 2 ? TF_24_8_FLOAT : TF_24_8);
                if (p.is_float) return format == TF_32_FLOAT;
                return format == TF_8_8_8_8 || (as16_links && !p.unlike && format == TF_8_8_8_8_AS_16_16_16_16);
            };
            const pending_surface *link = nullptr;
            const auto &pending = slims(); // (the same order and indices as unsettled's)
            // What the list answers about this texture's range (pending_list::about: kept between draws). By value: a
            // later ask may take its place.
            const pending_list::answer here = unsettled_list->about(address, bytes);
            const auto links = [&](const pending_surface &p) {
                // (No rectangles: something else was resolved, or exported, over its bytes since.)
                return p.picture && p.rects_n && pictured_as(p) && dimension == 1 && !stacked && tiled && pitch == p.pitch &&
                       !p.rect_x && !p.rect_y && width == p.rect_w && height == p.rect_h && ((c[1] >> 6) & 3) == p.endian;
            };
            if (!here.more) {
                for (u32 k = 0; k < here.starts_n; ++k)
                    if (links(unsettled[here.starts[k]])) link = &unsettled[here.starts[k]];
            } else {
                for (size_t i = 0; i < pending.size(); ++i)
                    if (pending[i].begin == address && links(unsettled[i])) link = &unsettled[i];
            }
            // A strip read by itself: decoded from its bytes now, with a picture of its own from its next resolve on.
            for (u32 k = 0; k < here.starts_n && !link; ++k)
                if (const pending_surface &p = unsettled[here.starts[k]]; p.spared && pictured_as(p) && dimension == 1 && !stacked && tiled && pitch == p.pitch &&
                                                                          width <= p.pitch && height <= p.height && ((c[1] >> 6) & 3) == p.endian)
                    out.strip_wanted = address + 1;
            // Composed (XBOX360_COMPOSED_LINKS=0: none): the newest resolve into this address holds a picture of the whole
            // surface, and the rectangles it stands for cover the texture's texels from the origin (the same pitch, tiled,
            // 2D); its bytes in the same order of 32, or an 8:8:8:8 texture's in the other (8in32 against none).
            bool reversed = false;
            static const bool composed_links = [] {
                const char *v = test_env("XBOX360_COMPOSED_LINKS");
                return !v || v[0] != '0';
            }();
            if (!link && composed_links && dimension == 1 && !stacked && tiled) {
                const pending_surface *q = nullptr;
                if (!here.more) {
                    if (here.starts_n) q = &unsettled[here.starts[here.starts_n - 1]];
                } else {
                    for (size_t i = pending.size(); i-- > 0 && !q;)
                        if (pending[i].begin == address) q = &unsettled[i];
                }
                const u32 texture_endian = (c[1] >> 6) & 3;
                // XBOX360_REVERSED_LINKS=1: also an 8:8:8:8 texture reading the bytes in the other order of 32 (its view's
                // components reversed). Off: no game seen needing it, the reversal not checked against a decode.
                static const bool reversed_links = test_env("XBOX360_REVERSED_LINKS") && test_env("XBOX360_REVERSED_LINKS")[0] == '1';
                const bool order = q && (texture_endian == q->endian ||
                                         (reversed_links && !q->is_float && !q->depth &&
                                          ((texture_endian == 2 && q->endian == 0) || (texture_endian == 0 && q->endian == 2))));
                if (q && q->picture && q->rects_n && order && pictured_as(*q) && pitch == q->pitch &&
                    width <= q->pitch && height <= q->height) {
                    // (Else one resolved in part over what another surface left there: XBOX360_PART_LINKS=0: made from the bytes.)
                    static const bool part_links = !(test_env("XBOX360_PART_LINKS") && test_env("XBOX360_PART_LINKS")[0] == '0');
                    if (rects_cover(*q, width, height) || (part_links && rest_is_anothers(unsettled, *q))) {
                        link = q;
                        reversed = texture_endian != q->endian;
                    }
                }
                // XBOX360_LINK_WHY=address: each texture there not linked, with the newest resolve into it (its first 200).
                static const u32 why_at = test_env("XBOX360_LINK_WHY") ? static_cast<u32>(std::strtoul(test_env("XBOX360_LINK_WHY"), nullptr, 16)) : 0;
                static u32 why_lines = 0;
                if (!link && why_at == address && why_lines < 200) {
                    ++why_lines;
                    std::fprintf(stderr, "[xenos link why] %08x format %u %ux%u pitch %u endian %u: ", address, format, width, height, pitch, texture_endian);
                    if (!q) std::fprintf(stderr, "no pending resolve begins there\n");
                    else {
                        std::fprintf(stderr, "newest picture %d float %d pitch %u height %u endian %u swap %d rects %u:", int(q->picture), int(q->is_float), q->pitch,
                                     q->height, q->endian, int(q->swap), q->rects_n);
                        for (u32 i = 0; i < q->rects_n; ++i) std::fprintf(stderr, " (%u,%u %ux%u)", q->rects[i][0], q->rects[i][1], q->rects[i][2], q->rects[i][3]);
                        u32 others = 0;
                        for (const auto &p : unsettled)
                            if (u64{address} < p.end && u64{address} + bytes > p.begin) ++others;
                        std::fprintf(stderr, "; %u pending over it\n", others);
                    }
                }
            }
            // XBOX360_LINK_CENSUS=1: each kind of texture read from a pending resolve that its
            // picture does not stand for (decoded from the GPU copy, or settled), at its 1st, 100th
            // and 10,000th time: its layout and the resolve's it overlaps.
            static const bool link_census = test_env("XBOX360_LINK_CENSUS") != nullptr;
            if (link_census && !link) {
                static std::map<std::string, u64> seen;
                const pending_surface *near = nullptr;
                for (const auto &p : unsettled)
                    if (u64{address} < p.end && u64{address} + bytes > p.begin) near = &p;
                char key[320];
                std::snprintf(key, sizeof key,
                              "format %u dim %u%s %ux%u pitch %u%s endian %u offset %d; resolve %ux%u at (%u,%u) pitch %u endian %u picture %d float %d",
                              format, dimension, stacked ? " stacked" : "", width, height, pitch, tiled ? " tiled" : "", (c[1] >> 6) & 3,
                              near ? static_cast<i32>(address - near->begin) : 0, near ? near->rect_w : 0, near ? near->rect_h : 0,
                              near ? near->rect_x : 0, near ? near->rect_y : 0, near ? near->pitch : 0, near ? near->endian : 0,
                              near ? int(near->picture) : -1, near ? int(near->is_float) : -1);
                const u64 n = ++seen[key];
                if (n == 1 || n == 100 || n == 10000) std::fprintf(stderr, "[xenos link] %llu: %s\n", static_cast<unsigned long long>(n), key);
            }
            // XBOX360_NO_PENDING_AT=address[,address...] (a debugging aid): a texture there never decoded from a GPU
            // copy (settled and read from RAM instead), to tell that path's decode from the rest.
            static const std::vector<u32> no_pending_at = [] {
                std::vector<u32> v;
                for (const char *e = test_env("XBOX360_NO_PENDING_AT"); e && *e;) {
                    char *end{};
                    v.push_back(static_cast<u32>(std::strtoul(e, &end, 16)));
                    e = *end == ',' ? end + 1 : end;
                    if (end == e && *e != ',') break;
                }
                return v;
            }();
            if (!link && gpu_memory_on() && std::find(no_pending_at.begin(), no_pending_at.end(), address) == no_pending_at.end()) {
                // Every pending resolve it overlaps kept in one of the renderer's GPU copies (one
                // region), its bytes within the range that region's pending resolves span: decoded
                // there from what the resolves wrote.
                const u32 region = here.region;
                const bool one = here.one;
                const u64 lo = here.lo, hi = here.hi;
                if (one && region && texture_gpu_kind(format) >= 0) {
                    out.texture_pending[slot] = address + 1;
                    if (lo <= address && u64{address} + bytes <= hi) {
                        census("pending");
                        if (dimension && !out.strip_wanted) pictured(address, bytes);
                        continue;
                    }
                    census("overlay");
                    // Running past that range (rows past the resolves' extent, or earlier resolves'
                    // strips retired since): the rest is in RAM. Its bytes as they are, the range's
                    // laid over them from the copy.
                    out.texture_overlay_begin[slot] = static_cast<u32>(std::max<u64>(lo, address));
                    out.texture_overlay_end[slot] = static_cast<u32>(std::min<u64>(hi, u64{address} + bytes));
                    // Keyed as a texture is (XBOX360_OVERLAY_KEYS=0: not, copied for each draw as before
                    // 2026-12-14): by its bytes in RAM (the write log's key), the pending resolves over it
                    // (each a serial: what the copy's range holds) and the range. The renderer keeps its
                    // decode under the key (texture_cache): a draw naming a key the index holds binds that,
                    // copied and decoded only when one of those changes. Far Cry 3 renders one 64x64 cell of a
                    // 1024x1024 atlas a frame; each of ~50 draws a frame reading the atlas had copied its 4 MB,
                    // the renderer uploading and decoding it again (2.6 GB a second).
                    static const bool overlay_keys = [] {
                        const char *v = test_env("XBOX360_OVERLAY_KEYS");
                        return !v || v[0] != '0';
                    }();
                    if (texture_index *idx = held_textures; idx && overlay_keys) {
                        const u32 faces = slices, stride = faces > 1 ? slice_gap : 0;
                        const u64 layout_words[3] = {u64{c[1] & 0xff} | u64{pitch} << 8 | u64{tiled} << 40 | u64{faces} << 41,
                                                     u64{width} << 32 | height, stride | texture_decode_bits(c) << 32};
                        const u64 seed = XXH3_64bits(layout_words, sizeof layout_words) ^ 0x6f7665726c6179ull;
                        u64 key = kept_region_key(*idx, idx->run, ram, ram_size, address, bytes, seed, "an overlaid texture", idx->log_kept,
                                                  idx->hashed);
                        for (const auto &p : pending)
                            if (u64{address} < p.end && u64{address} + bytes > p.begin) {
                                const u64 w[3] = {key, p.serial, u64{p.begin} << 32 | p.end};
                                key = XXH3_64bits(w, sizeof w);
                            }
                        {
                            const u64 w[2] = {key, u64{out.texture_overlay_begin[slot]} << 32 | out.texture_overlay_end[slot]};
                            key = XXH3_64bits(w, sizeof w) | 1;
                        }
                        out.texture_keys[slot] = key;
                        if (auto *const have = idx->held.find(key)) {
                            // Held: bound by its key alone.
                            have->used = ++idx->use;
                            out.texture_pending[slot] = 0;
                            out.texture_overlay_begin[slot] = out.texture_overlay_end[slot] = 0;
                            continue;
                        }
                        if (!copy_memory(ram, ram_size, address, bytes, out, out.textures[slot], "an overlaid texture", why, why_size)) return false;
                        hold_decoded(*idx, key, u64{width} * height * faces * host_texel_bytes(format));
                        continue;
                    }
                    if (!copy_memory(ram, ram_size, address, bytes, out, out.textures[slot], "an overlaid texture", why, why_size)) return false;
                    continue;
                }
            }
            if (!link && gather() > 0) {
                census("gathered");
                continue;
            }
            if (!link) {
                census("settle");
                if (resolves_kept && !here.one && dimension == 1 && !stacked && tiled && straddle_on()) note_straddled(address, static_cast<u32>(bytes), pitch);
                out.needs_settle = true;
                out.needs_settle_begin = address, out.needs_settle_end = static_cast<u32>(std::min<u64>(u64{address} + bytes, 0xffffffffu));
                static char detail[256];
                const pending_surface *near = nullptr;
                for (const auto &p : unsettled)
                    if (u64{address} < p.end && u64{address} + bytes > p.begin) near = &p;
                std::snprintf(detail, sizeof detail,
                              "a texture in a pending resolve, not its whole surface (texture %08x format %u dim %u %ux%u pitch %u%s "
                              "endian %u; resolve %08x %ux%u at (%u,%u) pitch %u endian %u picture %d)",
                              address, format, dimension, width, height, pitch, tiled ? " tiled" : "", (c[1] >> 6) & 3,
                              near ? near->begin : 0, near ? near->rect_w : 0, near ? near->rect_h : 0, near ? near->rect_x : 0,
                              near ? near->rect_y : 0, near ? near->pitch : 0, near ? near->endian : 0, near ? int(near->picture) : -1);
                out.needs_settle_why = detail;
                return true;
            }
            census(reversed ? "link reversed" : "link");
            out.texture_links[slot] = address + 1;
            out.texture_link_view[slot] = (width & 0x3fff) | (height & 0x3fff) << 14 | (reversed ? 1u << 31 : 0u);
            if (!out.strip_wanted) pictured(address, bytes);
            continue;
        }
        // Its mip levels (a 2D, cube or stacked texture's, those stored on their own and a packed tail's;
        // not a 3D texture's): their bytes from the mip address, copied beside the base's,
        // the renderer's image given those levels. None where they lie in a pending resolve, or
        // with XBOX360_MIPS=0 (the base alone, as before 2026-12-09).
        static const bool mips_off = [] {
            const char *v = test_env("XBOX360_MIPS");
            return v && v[0] == '0';
        }();
        const u32 mip_address = c[5] & ~0xfffu;
        u32 mip_count = 0, mip_bytes = 0;
        bool mips_left = false; // it has some, not to be read now
        mip_level levels[MAX_MIP_LEVELS];
        if (!mips_off && (dimension == 1 || dimension == 3) && mip_address && ((c[4] >> 6) & 0xf)) {
            const u32 layers = dimension == 3 ? 6 : depth;
            mip_count = mip_levels(format, width, height, tiled, (c[5] >> 11) & 1, (c[4] >> 6) & 0xf, levels, layers);
            if (mip_count) mip_bytes = levels[mip_count - 1].offset + levels[mip_count - 1].bytes * layers;
            if (mip_count && (u64{mip_address} + mip_bytes > ram_size || overlaps_pending(mip_address, mip_bytes))) mip_count = mip_bytes = 0, mips_left = true;
        }
        // XBOX360_TEXTURE_LOG=1 (a debugging aid): each texture a draw binds, the first time its
        // address, format and size are seen: what XBOX360_DEBUG_ONE_TEXTURE's addresses pick from.
        static const bool texture_log = test_env("XBOX360_TEXTURE_LOG") != nullptr;
        if (texture_log) {
            static std::set<std::tuple<u32, u32, u32, u32>> seen;
            if (seen.emplace(address, format, width, height).second)
                std::fprintf(stderr, "[xenos draw] texture %08x format %02x %ux%u pitch %u%s dimension %u%s endian %u signs %02x swizzle %03x "
                                     "exp %d filters %02x aniso %u mips %08x..%u (%u levels)%s; dwords %08x %08x %08x %08x %08x %08x; in the %s shader's slot %u\n",
                             address, format, width, height, pitch, tiled ? " tiled" : "", dimension, stacked ? " stacked" : "", c[1] & 3,
                             (c[0] >> 2) & 0xff, (c[3] >> 1) & 0xfff, static_cast<i32>(c[3] << 13) >> 26, (c[3] >> 19) & 0x3f,
                             (c[3] >> 25) & 7, mip_address, (c[4] >> 6) & 0xf, mip_count, ((c[5] >> 11) & 1) ? " packed" : "", c[0], c[1],
                             c[2], c[3], c[4], c[5], s.pixel ? "pixel" : "vertex", slot);
        }
        if (texture_index *idx = held_textures) {
            // Its key, as the renderer's cache keys it (xenos_renderer::draw): its layout (format and
            // endian, pitch, tiling, size, faces and their stride, its mip levels) and its bytes (its
            // mips' too), hashed where they lie.
            if (u64{address} + bytes > ram_size) return fail(why, why_size, "a texture outside RAM", address);
            const u32 faces = slices, stride = faces > 1 ? slice_gap : 0;
            const u64 layout_words[3] = {u64{c[1] & 0xff} | u64{pitch} << 8 | u64{tiled} << 40 | u64{faces} << 41 | u64{mip_count} << 52,
                                         u64{width} << 32 | height, stride | texture_decode_bits(c) << 32};
            const u64 seed = XXH3_64bits(layout_words, sizeof layout_words);
            // Which of its bytes its texels come from, by its shape (a 3D texture's: all). XBOX360_TEXEL_KEYS=0 (a test switch): all.
            static const bool by_texels = !(test_env("XBOX360_TEXEL_KEYS") && test_env("XBOX360_TEXEL_KEYS")[0] == '0');
            u32 map = 0;
            if (by_texels && dimension != 2) {
                const u64 words[2] = {seed, u64{base_x} | u64{base_y} << 16 | u64{(c[5] >> 11) & 1} << 32 | u64{(c[4] >> 6) & 0xf} << 33};
                const u64 shape = XXH3_64bits(words, sizeof words);
                if (idx->texel_map_of.size() > 65536) idx->texel_map_of.clear(), idx->texel_maps.clear(), std::fill(idx->known.begin(), idx->known.end(), texture_index::known_texture{});
                const auto [found, is_new] = idx->texel_map_of.try_emplace(shape, 0u);
                if (is_new) {
                    texel_map made = map_texels(format, pitch, width, height, base_x, base_y, tiled, faces, slice_gap, bytes, levels, mip_count, mip_bytes);
                    made.salt = shape;
                    if (!made.base.empty() || !made.mips.empty()) idx->texel_maps.push_back(std::move(made)), found->second = static_cast<u32>(idx->texel_maps.size());
                }
                map = found->second;
            }
            // Its bytes hashed, or its last hash kept where the RAM write log saw no store to them.
            const u64 key = texture_key(*idx, ram, ram_size, address, bytes, seed, mip_address, mip_bytes, mip_count, map ? &idx->texel_maps[map - 1] : nullptr);
            out.texture_keys[slot] = key;
            if (known && !mips_left) {
                std::copy_n(c, 6, known->words.begin());
                known->bytes = bytes, known->mip_bytes = mip_bytes, known->seed = seed, known->held = nullptr, known->epoch = 0;
                known->dimension = static_cast<u8>(t.dimension), known->mip_count = static_cast<u8>(mip_count), known->map = map;
            }
            if (auto *const have = idx->held.find(key)) {
                have->used = ++idx->use;
                continue;
            }
            if (!copy_memory(ram, ram_size, address, bytes, out, out.textures[slot], "a texture (new key)", why, why_size)) return false;
            if (mip_count && !copy_memory(ram, ram_size, mip_address, mip_bytes, out, out.texture_mips[slot], "a texture's mips", why, why_size))
                return false;
            // The renderer's from this draw on; the least recently used dropped past the limit.
            const u32 bc = idx->blocks ? texture_bc(format) : 0;
            const u64 decoded = (u64{width} * height * faces * host_texel_bytes(format) * (mip_count ? 4 : 3) / 3) >> (!bc ? 0 : bc == 1 || bc == 4 ? 3 : 2);
            idx->hold(key, decoded);
            ++idx->textures_copied, idx->texture_bytes_copied += bytes + mip_bytes;
            continue;
        }
        if (!copy_memory(ram, ram_size, address, bytes, out, out.textures[slot], "a texture", why, why_size)) return false;
        if (mip_count && !copy_memory(ram, ram_size, mip_address, mip_bytes, out, out.texture_mips[slot], "a texture's mips", why, why_size))
            return false;
    }
    return true;
}

bool shader_usable(const std::shared_ptr<const shader> &s, const char *which, char *why, size_t why_size) {
    if (!s) {
        std::snprintf(why, why_size, "Xenos draw: no %s shader loaded", which);
        return false;
    }
    if (!s->parsed) {
        std::snprintf(why, why_size, "%s", s->refused);
        return false;
    }
    return true;
}

// The render target's own state both draws and resolves need modelled.
bool target_known(const render_command &c, char *why, size_t why_size) {
    if (((c.reg(CTX::RB_SURFACE_INFO) >> 16) & 3) == 3) return fail(why, why_size, "an MSAA mode of 3", c.reg(CTX::RB_SURFACE_INFO));
    // Colour formats (Xenia's ColorRenderTargetFormat): 0 k_8_8_8_8, 5 k_16_16_16_16 (fixed point,
    // -32 to 32), 7 k_16_16_16_16_FLOAT, 0xE k_32_FLOAT; each target the command uses. 5 and 7 take 64
    // bits a pixel in EDRAM.
    for (u32 i = 0; i < 4; ++i) {
        if (!((c.color_targets() >> i) & 1)) continue;
        const u32 info = c.reg(CTX::color_info(i));
        const u32 f = (info >> 16) & 0xf;
        // 0xC (k_2_10_10_10_FLOAT_AS_16_16_16_16): 2:10:10:10 float as its base format, 32 bits a
        // pixel in EDRAM (Xenia's notes: not among the 64-bit formats).
        // 0xF (k_32_32_FLOAT): two 32-bit floats, 64 bits a pixel in EDRAM (Red Dead Redemption's).
        if (f != 0 && f != 1 && f != 2 && f != 3 && f != 4 && f != 5 && f != 6 && f != 7 && f != 0xc && f != 0xe && f != 0xf)
            return fail(why, why_size, "a render target format other than 8:8:8:8 (or gamma), 2:10:10:10 (unorm or float), 16:16 and 16:16:16:16 (fixed or float), 32-bit float and 32:32 float", info);
        // 4 (k_16_16, fixed point -32 to 32) and 6 (k_16_16_FLOAT): 32 bits a pixel in EDRAM, held as
        // the 16:16:16:16 targets are (half floats, four of them), blue and alpha unused.
        if (f == 4 || f == 6)
            report_unmodelled("xenos draw", "a 16:16 target: held as four floats (fixed point as 32-bit floats where the device can, float as halves; its EDRAM bits not the guest's where another "
                                            "format reads them)", info);
        // 1 (k_8_8_8_8_GAMMA): 8:8:8:8 in EDRAM, the pixel shader's red, green and blue gamma-encoded
        // as they are written (Xenos's piecewise-linear curve, xenos.frag's xenos_linear_to_gamma).
        if (f == 1)
            report_unmodelled("xenos draw", "an 8:8:8:8 gamma target: its colour gamma-encoded on the way in and blended so, "
                                            "where the chip may blend in linear (no source)", info);
        // 2 (k_2_10_10_10): unsigned normalised, 10 bits red, green and blue and 2 alpha, 32 bits a
        // pixel in EDRAM.
        if (f == 2)
            report_unmodelled("xenos draw", "a 2:10:10:10 target: the host's 10:10:10:2, rounded and clamped by the host's own unsigned "
                                            "normalised rules", info);
        // Each clamped to its range as the pixel shader writes it (xenos.frag's xenos_held), its values
        // finer than the chip's steps (not rounded to them; nor blending's results).
        if (f == 3 || f == 0xc)
            report_unmodelled("xenos draw", "a 2:10:10:10 float target (7e3 colour in [0, 32), 2-bit alpha): kept as half floats, "
                                            "clamped to its range as written, not rounded to its steps", info);
        if (f == 4 || f == 5)
            report_unmodelled("xenos draw", "a 16:16 or 16:16:16:16 fixed-point target (-32 to 32): kept as 32-bit floats (half floats "
                                            "where the device cannot), clamped to its range as written, not rounded to its steps", info);
        // The exponent bias (bits 20-25, signed): the pixel shader's colour into the target times
        // 2^bias, all four components, after the alpha test and before blending (Xenia's notes give the
        // scale; the components and the order are inferred).
        if ((info >> 20) & 0x3f)
            report_unmodelled("xenos draw", "a render target's exponent bias: the pixel shader's colour times 2^bias, all four "
                                            "components, after the alpha test and before blending (inferred)", info);
    }
    if (!(c.reg(CTX::RB_SURFACE_INFO) & 0x3fff)) return fail(why, why_size, "a render target of no pitch", c.reg(CTX::RB_SURFACE_INFO));
    return true;
}

bool capture_draw(const u8 *ram, u64 ram_size, render_command &out, bool &recorded, char *why, size_t why_size) {
    const u32 color_mask = out.reg(CTX::RB_COLOR_MASK), depth = out.reg(CTX::RB_DEPTHCONTROL);
    // Nothing written: no colour, no depth or stencil (a memory export is made before, xenos_cp).
    if (!(color_mask & 0xffff) && !(depth & 3)) {
        recorded = false;
        return true;
    }
    // A tessellated draw (VGT_OUTPUT_PATH_CNTL 0x2284's path_select 1, line, triangle or quad patches
    // 0x10-0x12; Halo 3's water, by Xenia's notes): tessellation is not modelled. Not drawn, loudly,
    // the game going on without it.
    if ((out.reg(CTX::VGT_OUTPUT_PATH_CNTL) & 3) == 1 && (out.initiator & 0x3f) >= 0x10 && (out.initiator & 0x3f) <= 0x12) {
        report_unmodelled("xenos draw", "a tessellated draw (patches): not drawn (tessellation is not modelled)", out.initiator & 0x3f);
        recorded = false;
        return true;
    }
    out.what = render_command::kind::draw; // color_targets reads it
    if (color_mask & 0xfff0) report_unmodelled("xenos draw", "drawing to render targets 1-3: each its own image, by its RB_COLORn_INFO, blend and mask");
    // Alpha to mask (RB_COLORCONTROL bit 4): the host's alpha to coverage on colour 0's alpha; its
    // dither offsets (bits 24-31) not modelled, a single-sampled target's coverage by the host's rule.
    if (out.reg(CTX::RB_COLORCONTROL) & 0x10)
        report_unmodelled("xenos draw", "alpha to mask: the host's alpha to coverage (its dither offsets, bits 24-31, not modelled)",
                          out.reg(CTX::RB_COLORCONTROL) >> 24);
    if ((out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 3) & 3) return fail(why, why_size, "polygon modes", out.reg(CTX::PA_SU_SC_MODE_CNTL));
    // The pixel shader's generated parameters (param_gen, bit 18): its register SQ_CONTEXT_MISC
    // bits 8-15 gets the pixel's position, facing and point coordinates (xenos.frag's
    // xenos_param_gen). Its generated index (gen_index_pix, bit 19) is not modelled yet.
    if (out.reg(CTX::SQ_PROGRAM_CNTL) & (1u << 19)) return fail(why, why_size, "the pixel shader's generated index", out.reg(CTX::SQ_PROGRAM_CNTL));
    if ((out.reg(CTX::SQ_PROGRAM_CNTL) >> 18) & 1) {
        if (((out.reg(CTX::SQ_CONTEXT_MISC) >> 8) & 0xff) >= 64)
            return fail(why, why_size, "the pixel shader's generated parameters past its registers", out.reg(CTX::SQ_CONTEXT_MISC));
        report_unmodelled("xenos draw", "the pixel shader's generated parameters: |xy| the pixel (less the window offset where applied), x negative on a back face, y on a point, z on a line; zw a point's coordinates, else 0 (Xenia's notes)");
    }
    for (u32 i = 0; i < 4; ++i) {
        if (!((out.color_targets() >> i) & 1)) continue;
        const u32 blend = out.reg(CTX::blend_control(i));
        for (u32 factor : {blend & 0x1f, (blend >> 8) & 0x1f, (blend >> 16) & 0x1f, (blend >> 24) & 0x1f})
            if (factor == 2 || factor == 3 || factor > 16) return fail(why, why_size, "a blend factor (unknown)", blend);
        if (((blend >> 5) & 7) > 4 || ((blend >> 21) & 7) > 4) return fail(why, why_size, "a blend function", blend);
    }
    const u32 prim = out.initiator & 0x3f;
    if ((prim < 1 || prim > 6) && prim != 8 && prim != 13)
        return fail(why, why_size, "a primitive type other than lists, strips, fans, rectangles and quads", out.initiator);
    if (prim == 13 && (out.initiator >> 16) % 4) return fail(why, why_size, "a quad list of a partial quad", out.initiator);
    if (prim == 8 && (out.initiator >> 16) % 3) return fail(why, why_size, "a rectangle list of a partial rectangle", out.initiator);
    if (!target_known(out, why, why_size)) return false;
    {
        const part_timer timed{out.capture_parts[0]};
        if (!copy_vertices(*out.vs, out.vs_met, out.ps.get(), out.ps_met, ram, ram_size, out, why, why_size)) return false;
    }
    if (!out.needs_settle) {
        static const bool off = test_env("XBOX360_NO_SCREEN_EXTENT") != nullptr;
        u32 x1 = 0, y1 = 0;
        // (Read only for the draws that use them: an unbounded scissor's, single rectangles, and those that may be one in columns.)
        const bool unbounded = ((out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR) >> 16) & 0x7fff) >= 8192;
        const bool single = prim == 8 && ((out.initiator >> 16) == 3 || (!(out.reg(CTX::PA_CL_VTE_CNTL) & 0x100) && rectangle_columns(out)));
        std::vector<float> xs, ys;
        bool clip_space = false;
        // XBOX360_CLIP_COVER=0 (a test switch): no cover for rectangles in clip space.
        static const bool clip_cover_off = test_env("XBOX360_CLIP_COVER") && test_env("XBOX360_CLIP_COVER")[0] == '0';
        out.cover_transformed = false;
        out.cover_exact = false;
        if (!off && (unbounded || single) && screen_positions(*out.vs, out.vs_met, out, ram, ram_size, xs, ys, clip_space) && !(clip_space && clip_cover_off)) {
            if (unbounded && !clip_space && screen_extent(out, xs, ys, x1, y1)) out.extent_x1 = x1, out.extent_y1 = y1;
            bool exact = false;
            rectangle_cover(xs, ys, out, exact);
            out.cover_exact = exact;
            out.cover_transformed = clip_space;
            out.flat = 0;
            if (exact && out.ps && !clip_space) flat_rectangle(out, ram, ram_size);
        } else {
            out.flat = 0;
        }
        // XBOX360_EXTENT_LOG=n: the first n draws' extents (0 where none), by their order.
        static long extent_log = test_env("XBOX360_EXTENT_LOG") ? std::atol(test_env("XBOX360_EXTENT_LOG")) : 0;
        // XBOX360_EXTENT_ONLY=a,b (a bisecting aid): extents for draws a to b-1 only.
        static long only_a = -1, only_b = -1;
        static const bool only = [] {
            const char *e = test_env("XBOX360_EXTENT_ONLY");
            if (!e) return false;
            only_a = std::atol(e);
            const char *c = std::strchr(e, ',');
            only_b = c ? std::atol(c + 1) : only_a + 1;
            return true;
        }();
        if (only && (extent_draw < only_a || extent_draw >= only_b)) out.extent_x1 = out.extent_y1 = 0;
        // XBOX360_TARGET_DUMP=folder,n,a-b,...: the depth, stencil and first colour target the nth
        // draws (by the same order; a to b each) see, read back before they draw (the renderer's
        // files; XBOX360_TARGET_DUMP_RECT=x0,y0,x1,y1 crops them).
        static const std::vector<std::pair<long, long>> dumps = [] {
            std::vector<std::pair<long, long>> v;
            const char *e = test_env("XBOX360_TARGET_DUMP");
            for (const char *c = e ? std::strchr(e, ',') : nullptr; c; c = std::strchr(c + 1, ',')) {
                char *end{};
                const long a = std::strtol(c + 1, &end, 10);
                v.push_back({a, *end == '-' ? std::strtol(end + 1, nullptr, 10) : a});
            }
            return v;
        }();
        // (XBOX360_TARGET_DUMP_AT_DUMP=1: none before the dump begins, numbered from its first draw.)
        static const bool at_dump = test_env("XBOX360_TARGET_DUMP_AT_DUMP") != nullptr;
        if (!at_dump || target_dump_base)
            for (const auto &[a, b] : dumps)
                if (extent_draw - target_dump_base >= a && extent_draw - target_dump_base <= b) out.dump = static_cast<u32>(extent_draw - target_dump_base) + 1;
        // XBOX360_DEBUG_ZFUNC_DRAWS=a-b:f (a bisecting aid): draws a to b (by the same order) that test
        // depth given z function f (0-7) instead of their own.
        static long zf_a = -1, zf_b = -1, zf_f = -1;
        static const bool zf = [] {
            const char *e = test_env("XBOX360_DEBUG_ZFUNC_DRAWS");
            return e && std::sscanf(e, "%ld-%ld:%ld", &zf_a, &zf_b, &zf_f) == 3;
        }();
        if (zf && extent_draw >= zf_a && extent_draw <= zf_b && (out.reg(CTX::RB_DEPTHCONTROL) & 2)) {
            u32 &dc = out.reg_of(CTX::RB_DEPTHCONTROL);
            dc = (dc & ~0x70u) | (static_cast<u32>(zf_f & 7) << 4);
        }
        if (extent_log > 0) {
            --extent_log;
            std::fprintf(stderr, "[xenos extent] draw %ld: %u,%u prim %u count %u vte %08x br %08x mode %08x woff %08x color %08x depth %08x surface %08x zc %08x cm %08x st %08x bf %08x clip %08x blend %08x colorctl %08x edram %08x vs %016llx ps %016llx\n",
                         extent_draw, out.extent_x1, out.extent_y1, out.initiator & 0x3f, out.initiator >> 16, out.reg(CTX::PA_CL_VTE_CNTL),
                         out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR), out.reg(CTX::PA_SU_SC_MODE_CNTL), out.reg(CTX::PA_SC_WINDOW_OFFSET),
                         out.reg(CTX::RB_COLOR_INFO), out.reg(CTX::RB_DEPTH_INFO), out.reg(CTX::RB_SURFACE_INFO), out.reg(CTX::RB_DEPTHCONTROL), out.reg(CTX::RB_COLOR_MASK), out.reg(CTX::RB_STENCILREFMASK),
                         out.reg(CTX::RB_STENCILREFMASK_BF), out.reg(CTX::PA_CL_CLIP_CNTL), out.reg(CTX::RB_BLENDCONTROL0), out.reg(CTX::RB_COLORCONTROL),
                         out.reg(CTX::RB_MODECONTROL),
                         static_cast<unsigned long long>(out.vs->hash), static_cast<unsigned long long>(out.ps ? out.ps->hash : 0));
        }
        ++extent_draw;
    }
    {
        const part_timer timed{out.capture_parts[1]};
        if (!out.needs_settle && !copy_textures(*out.ps, out.ps_met, ram, ram_size, out, why, why_size)) return false;
        if (!out.needs_settle && !copy_textures(*out.vs, out.vs_met, ram, ram_size, out, why, why_size)) return false;
    }
    if (out.needs_settle) return true;
    out.what = render_command::kind::draw;
    recorded = true;
    return true;
}

// A resolve: the rectangle is the corners its draw gives (a rectangle list of three vertices),
// read from its vertex buffer as Xenia reads them: the first fetch's two floats. It copies the
// rectangle of render target 0 to memory (RB_COPY_CONTROL's copy command), then clears it in the
// colour and depth targets where bits 8 and 9 say.
bool capture_resolve(const u8 *ram, u64 ram_size, render_command &out, bool &recorded, char *why, size_t why_size) {
    const u32 control = out.reg(CTX::RB_COPY_CONTROL), info = out.reg(CTX::RB_COPY_DEST_INFO);
    recorded = false;
    // Copy command 3 (Xenia's kNull; freedreno's Adreno 2xx RB_COPY_CONTROL has no such field): no
    // copy. The 1888 kernel's EDRAM training issues one after filling 1600x1632 pixels, with its
    // destination at physical 0, the hypervisor's own code, which a copy would overwrite while the
    // console goes on running it (inferred from that; the hypervisor's memory at 0 compared before
    // and after on hardware would settle it).
    out.copy = ((control >> 20) & 3) != 3;
    // XBOX360_DROP_RESOLVES=address[,address...] (a debugging aid): resolves into those destinations copy nothing.
    static const std::vector<u32> dropped = [] {
        std::vector<u32> v;
        for (const char *e = test_env("XBOX360_DROP_RESOLVES"); e && *e;) {
            char *end{};
            v.push_back(static_cast<u32>(std::strtoul(e, &end, 16)));
            if (end == e || *end != ',') break;
            e = end + 1;
        }
        return v;
    }();
    if (!dropped.empty() && std::find(dropped.begin(), dropped.end(), out.reg(CTX::RB_COPY_DEST_BASE)) != dropped.end()) {
        out.copy = false;
        if (!((control >> 8) & 3)) return true;
    }
    out.clear_color = (control >> 8) & 1;
    out.clear_depth = (control >> 9) & 1;
    if (!out.copy) {
        report_unmodelled("xenos draw", "a resolve's copy command 3 (null): no copy (inferred: its destination was RAM's start)");
        if (!out.clear_color && !out.clear_depth) return true;
    }
    if ((control & 7) > 4) return fail(why, why_size, "a resolve's source past the depth target", control);
    out.what = render_command::kind::resolve; // color_targets reads it
    const bool depth_source = out.depth_resolve();
    if (depth_source && out.clear_color) return fail(why, why_size, "a depth resolve clearing colour", control);
    if (out.clear_depth && ((out.reg(CTX::RB_DEPTH_INFO) >> 16) & 1))
        report_unmodelled("xenos draw", "a floating-point depth target (D24FS8) cleared: RB_DEPTH_CLEAR's bits 8-31 as 20e4 (Xenia's notes)");
    if ((out.initiator & 0x3f) != 8 || (out.initiator >> 16) != 3)
        return fail(why, why_size, "a resolve drawn other than as one rectangle", out.initiator);
    if (!target_known(out, why, why_size)) return false;
    const auto &steps = out.vs->program.steps;
    if (steps.empty() || steps[0].what != UCODE::step::kind::vertex_fetch || steps[0].guard >= 0 || steps[0].vfetch.format != VF_32_32_FLOAT)
        return fail(why, why_size, "a resolve whose vertex shader does not fetch two floats first", out.vs->words.empty() ? 0 : out.vs->words[0]);
    const auto &f = steps[0].vfetch;
    const u32 d0 = out.fetch[2 * f.slot], d1 = out.fetch[2 * f.slot + 1];
    float lo[2] = {INFINITY, INFINITY}, hi[2] = {-INFINITY, -INFINITY};
    for (u32 v = 0; v < 3; ++v) {
        const u32 at = (d0 & ~3u) + 4 * ((v + out.reg(CTX::VGT_INDX_OFFSET)) * f.stride + f.offset);
        if (u64{at} + 8 > ram_size) return fail(why, why_size, "a resolve's vertices outside RAM", at);
        note_read(at, 8);
        for (u32 i = 0; i < 2; ++i) {
            u32 le = 0;
            std::memcpy(&le, ram + at + 4 * i, 4);
            const float p = std::bit_cast<float>(swap(le, d1 & 3));
            lo[i] = std::min(lo[i], p);
            hi[i] = std::max(hi[i], p);
        }
    }
    // Pixel centres at whole coordinates (PA_SU_VTX_CNTL.pix_center 0, Direct3D's): the corners sit
    // half a pixel out.
    const float centre = (out.reg(CTX::PA_SU_VTX_CNTL) & 1) ? 0.0f : 0.5f;
    const float x0 = lo[0] + centre, y0 = lo[1] + centre, x1 = hi[0] + centre, y1 = hi[1] + centre;
    if (x0 < 0 || y0 < 0 || x0 != std::floor(x0) || y0 != std::floor(y0) || x1 != std::floor(x1) || y1 != std::floor(y1) || x1 <= x0 ||
        y1 <= y0)
        return fail(why, why_size, "a resolve rectangle not on whole pixels", std::bit_cast<u32>(lo[0]));
    // As Xenia's GetResolveInfo: moved by the window offset where vertices are
    // (PA_SU_SC_MODE_CNTL bit 16), clamped to the window scissor (itself moved unless its bit 31
    // says not), expanded to 8 pixels as Direct3D's resolve rounds, and kept within the surface's
    // pitch. The one rectangle is both the EDRAM's and the destination's: Direct3D's tiled
    // rendering sets the destination's base for the tile.
    const auto signed15 = [](u32 v) { return static_cast<i32>(v << 17) >> 17; };
    const u32 offset = out.reg(CTX::PA_SC_WINDOW_OFFSET);
    const i32 wx = signed15(offset), wy = signed15(offset >> 16);
    i32 rx0 = static_cast<i32>(x0), ry0 = static_cast<i32>(y0), rx1 = static_cast<i32>(x1), ry1 = static_cast<i32>(y1);
    if ((out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 16) & 1) {
        rx0 += wx;
        rx1 += wx;
        ry0 += wy;
        ry1 += wy;
    }
    const u32 tl = out.reg(CTX::PA_SC_WINDOW_SCISSOR_TL), br = out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR);
    i32 sx0 = static_cast<i32>(tl & 0x7fff), sy0 = static_cast<i32>((tl >> 16) & 0x7fff);
    i32 sx1 = static_cast<i32>(br & 0x7fff), sy1 = static_cast<i32>((br >> 16) & 0x7fff);
    if (!(tl >> 31)) {
        sx0 += wx;
        sx1 += wx;
        sy0 += wy;
        sy1 += wy;
    }
    sx0 = std::max(sx0, 0);
    sy0 = std::max(sy0, 0);
    rx0 = std::clamp(rx0, sx0, std::max(sx0, sx1));
    rx1 = std::clamp(rx1, sx0, std::max(sx0, sx1));
    ry0 = std::clamp(ry0, sy0, std::max(sy0, sy1));
    ry1 = std::clamp(ry1, sy0, std::max(sy0, sy1));
    rx0 &= ~7;
    ry0 &= ~7;
    rx1 = (rx1 + 7) & ~7;
    ry1 = (ry1 + 7) & ~7;
    const i32 pitch_aligned = static_cast<i32>(out.reg(CTX::RB_SURFACE_INFO) & 0x3fff) & ~7;
    rx0 = std::min(rx0, pitch_aligned);
    rx1 = std::min(rx1, pitch_aligned);
    if (rx1 <= rx0 || ry1 <= ry0) return fail(why, why_size, "a resolve rectangle left empty by its scissor", out.reg(CTX::PA_SC_WINDOW_SCISSOR_BR));
    out.rect_x = static_cast<u32>(rx0);
    out.rect_y = static_cast<u32>(ry0);
    out.rect_w = static_cast<u32>(rx1 - rx0);
    out.rect_h = static_cast<u32>(ry1 - ry0);
    out.memory.clear();
    if (out.copy) {
        // A multisampled target resolves its samples averaged: copy_sample_select 6 (Xenia's k0123),
        // or 4 (k01) on a 2x target, where samples 0 and 1 are all of them. One sample below.
        const u32 msaa = (out.reg(CTX::RB_SURFACE_INFO) >> 16) & 3, select = (control >> 4) & 7;
        // A multisampled depth target: one sample of each pixel (select 0-3, below its count), read
        // by the renderer's compute pass (xenos_depth_sample.comp); Mirror's Edge, Mass Effect 2 and Halo
        // 3 resolve sample 0. The guest's sample numbering taken as the host's.
        // Depth is not averaged (Xenia's notes): a select that averages takes the first sample of its set, 4 (samples 0
        // and 1) and 6 (all) sample 0, 5 (2 and 3) sample 2 on a 4x target; Crackdown resolves its 4x depth with 6. The
        // command's own select put to that sample, as the renderer reads it.
        if (depth_source && msaa) {
            u32 sample = select;
            if (select == 4 || select == 6 || (select == 5 && msaa == 1)) sample = 0;
            else if (select == 5) sample = 2;
            if (sample >= (msaa == 1 ? 2u : 4u)) return fail(why, why_size, "a multisampled depth target's resolve of a sample past its count", control);
            if (sample != select) {
                report_unmodelled("xenos draw", "a multisampled depth target's resolve averaging samples: the set's first sample, depth not averaged (Xenia's notes), by select", select);
                out.reg_of(CTX::RB_COPY_CONTROL) = (control & ~0x70u) | sample << 4;
            }
            report_unmodelled("xenos draw", "a multisampled depth target's resolve: one sample, the host's of that number", sample);
        }
        // One sample of a multisampled colour target (select 0-3, below its count; Just Cause's 2x
        // targets resolve sample 0): read by the renderer's compute pass (xenos_colour_sample.comp),
        // the guest's sample numbering taken as the host's. A 4x target's pairs (4, 5) not modelled.
        if (msaa && !depth_source && select != 6 && !(msaa == 1 && select == 4)) {
            if (select >= (msaa == 1 ? 2u : 4u)) return fail(why, why_size, "resolving two samples of a 4x target averaged", control);
            report_unmodelled("xenos draw", "a multisampled colour target's resolve of one sample: the host's of that number", select);
        }
        // The copy command (bits 20-21): convert (1), or raw (0), the target's bits as they are: the
        // same bits for every source and destination allowed below (each the source's own 32-bit
        // layout), so long as a raw copy does not ask red and blue swapped.
        const u32 command = (control >> 20) & 3;
        if (command > 1) return fail(why, why_size, "a resolve's copy command other than convert or raw", control);
        // Into a texture array's or 3D texture's slice (copy_dest_array, bit 3; the slice, bits 4-6:
        // Dead Space 2's first gameplay, slice 0): the slice laid out as a 2D tiled surface at its
        // stride from the destination's base, as the renderer reads an array's or 3D texture's slices
        // (the XDK's 3D tiling not modelled: the same bytes to the GPU, not as a console's CPU would
        // see them). The command's own registers moved to that slice, so every path after this one
        // takes it as a 2D resolve there.
        if (info & 0x78) {
            if (!(info & 8)) return fail(why, why_size, "a resolve's slice set without copy_dest_array", info);
            const u32 slice = (info >> 4) & 7, dest_pitch = out.reg(CTX::RB_COPY_DEST_PITCH);
            // Into a 3D texture of 32-bit texels in 32x32 slices (Rise of the Tomb Raider builds its
            // colour-grading LUT so, a slice a resolve, the base moved on by eight slices' 32 KB every
            // eight): its texels where the 3D layout puts them (xenos_tiling.h tiled_offset_3d_32, as
            // the renderer reads such a texture), from the base of the slice's group of four (16 KB);
            // the renderer told by copy_dest_array kept set with the slice in bits 4-6 (z bit 2, the
            // group's parity, turns the layout's crossed bit: a slice of an odd group written as if even
            // put Rise of the Tomb Raider's LUT slices 4-7 of each eight out of place, its menus green).
            const u32 df = (info >> 7) & 0x3f, sfmt = (out.reg(CTX::color_info(out.resolve_source())) >> 16) & 0xf;
            if (!depth_source && (sfmt == 0 || sfmt == 1 || sfmt == 0xe) && (df == 6 || df == 36) && (dest_pitch & 0x3fff) == 32 && ((dest_pitch >> 16) & 0x3fff) <= 32) {
                out.reg_of(CTX::RB_COPY_DEST_BASE) = out.reg(CTX::RB_COPY_DEST_BASE) + (slice >> 2) * 16384;
                out.reg_of(CTX::RB_COPY_DEST_INFO) = (info & ~0x78u) | 8u | slice << 4;
                report_unmodelled("xenos draw", "a resolve into a 3D texture's slice (32-bit texels, 32x32 slices): by the 3D layout, by slice", slice);
            } else {
            const u32 offset = slice ? slice_stride((info >> 7) & 0x3f, dest_pitch & 0x3fff, (dest_pitch >> 16) & 0x3fff, true) * slice : 0;
            out.reg_of(CTX::RB_COPY_DEST_BASE) = out.reg(CTX::RB_COPY_DEST_BASE) + offset;
            out.reg_of(CTX::RB_COPY_DEST_INFO) = info & ~0x78u;
            report_unmodelled("xenos draw",
                              "a resolve into an array or 3D texture's slice: a 2D tiled surface at the slice's stride (the XDK's 3D tiling not modelled), by slice",
                              slice);
            }
        }
        if (command == 0) {
            if ((info >> 24) & 1) return fail(why, why_size, "a raw resolve swapping red and blue", info);
            report_unmodelled("xenos draw", "a raw resolve: copied as a conversion (the same bits for the formats allowed)");
        }
        // The destination's format (Xenia's ColorFormat numbering): an 8:8:8:8 target's 8:8:8:8 (6), a
        // 32-bit float target's 32-bit float (k_32_FLOAT, 36): the same bits either way.
        // A depth target's words go out as they are (8:8:8:8, its number type unsigned normalised or
        // integer): depth in bits 8-31 (24-bit unsigned normalised, or 20e4 for D24FS8), stencil 0-7.
        if (depth_source) {
            if (((info >> 7) & 0x3f) != 6 || (((info >> 13) & 7) != 0 && ((info >> 13) & 7) != 2))
                return fail(why, why_size, "a depth resolve's format other than 8:8:8:8", info);
            report_unmodelled("xenos draw", "a depth resolve: the depth target's words (depth bits 8-31, stencil 0-7) as 8:8:8:8");
        }
        const u32 source_format = depth_source ? 0 : (out.reg(CTX::color_info(out.resolve_source())) >> 16) & 0xf;
        const u32 dest_format = (info >> 7) & 0x3f, number = (info >> 13) & 7;
        // A target the renderer keeps as half floats (16:16:16:16, fixed point or float; 2:10:10:10
        // float): into 16:16:16:16 (26), unsigned or signed normalised, 16:16:16:16 float (32), or
        // 2:10:10:10 (7) unsigned normalised, each value times 2^(the exponent bias, bits 16-21,
        // signed) first: the renderer converts them at retirement. A 16:16 target (fixed point or
        // float) into 16:16 (25), normalised, or 16:16 float (31).
        const bool wide_source = source_format == 2 || source_format == 3 || source_format == 4 || source_format == 5 ||
                                 source_format == 6 || source_format == 7 || source_format == 0xc;
        const bool two_source = source_format == 4 || source_format == 6;
        // A 32:32 float target (0xF): into 32:32 float (37), 32-bit float (36, red alone) or 16:16
        // float (31, each rounded to a half), the float number type (7), no bias or swap; the
        // renderer converts them (its pixels two 32-bit floats).
        const bool pair_source = source_format == 0xf;
        if (pair_source) {
            if (!((dest_format == 37 || dest_format == 36 || dest_format == 31) && number == 7))
                return fail(why, why_size, "a 32:32 float target resolved into a format other than 32:32, 32 or 16:16 float", info);
            if ((info >> 24) & 1) return fail(why, why_size, "a 32:32 float resolve swapping red and blue", info);
            if ((info >> 16) & 0x3f) return fail(why, why_size, "a 32:32 float resolve's exponent bias", info);
            if (command == 0 && dest_format != 37) return fail(why, why_size, "a raw resolve of a 32:32 float target into another format", info);
            if (dest_format != 37)
                report_unmodelled("xenos draw", "a 32:32 float target resolved into 32-bit float (red) or 16:16 float (rounded to nearest even), by format", dest_format);
        }
        if (two_source) {
            // Or into 16-bit float (30) or 16 (24, normalised): red alone, two bytes a texel (Skyrim's; the train ride of Red
            // Dead Redemption's opening, which had stopped here).
            if (!(((dest_format == 25 || dest_format == 24) && number <= 1) || ((dest_format == 31 || dest_format == 30) && number == 7)))
                return fail(why, why_size, "a 16:16 target resolved into a format other than 16:16 or 16 (normalised) or their floats", info);
            if ((info >> 24) & 1) return fail(why, why_size, "a 16:16 resolve swapping red and blue", info);
            if (command == 0 && !(source_format == 6 && dest_format == 31 && !((info >> 16) & 0x3f)))
                return fail(why, why_size, "a raw resolve of a 16:16 target into another format", info);
            report_unmodelled("xenos draw", "a 16:16 target's resolve: from the renderer's floats, converted on the GPU or CPU", info);
        } else if (wide_source) {
            // Also into 8:8:8:8 (6, Fable II's), 10:11:11 and 11:11:10 (16, 17, unsigned normalised:
            // BioShock 2's), and 16:16:16:16 as integers (number 2 unsigned, 3 signed: Far Cry 3's).
            if (!((dest_format == 26 && number <= 3) || (dest_format == 32 && number == 7) ||
                  ((dest_format == 7 || dest_format == 6 || dest_format == 16 || dest_format == 17) && number == 0)))
                return fail(why, why_size, "a 16:16:16:16 or 2:10:10:10 float target resolved into a format other than 16:16:16:16 "
                                           "(normalised, integer or float), 2:10:10:10, 8:8:8:8, 10:11:11 or 11:11:10 unsigned", info);
            // Red and blue swapped (bit 24, Halo 3's 2:10:10:10 into 2:10:10:10): as the renderer converts.
            if ((info >> 24) & 1)
                report_unmodelled("xenos draw", "a 16:16:16:16 or 2:10:10:10 resolve swapping red and blue: red and blue exchanged before "
                                                "the conversion", info);
            if (command == 0 && !(source_format == 7 && dest_format == 32 && !((info >> 16) & 0x3f)))
                return fail(why, why_size, "a raw resolve of a 16:16:16:16 target into another format", info);
            report_unmodelled("xenos draw", "a 16:16:16:16 or 2:10:10:10 float target's resolve: from the renderer's floats (32-bit for fixed point where the device can, else halves), converted on the GPU or CPU", info);
        }
        const bool float_target = source_format == 0xe;
        // A 32-bit float target into 16-bit float (k_16_FLOAT, 30): each value rounded to a half, two
        // bytes a texel (the renderer converts them).
        const bool half_dest = float_target && dest_format == 30;
        if (half_dest) {
            if (command == 0) return fail(why, why_size, "a raw resolve of a 32-bit float target into 16-bit float", info);
            report_unmodelled("xenos draw", "a 32-bit float target resolved into 16-bit float: rounded to nearest even", info);
        }
        // An 8:8:8:8 target (or its gamma one) into a 16-bit packed format, unsigned normalised:
        // 1:5:5:5 (3), 5:6:5 (4), 6:5:5 (5), 8:8 (10) or 4:4:4:4 (15), each component rounded to its
        // bits, two bytes a texel (Red Dead Redemption's 4:4:4:4 and 5:6:5, red and blue swapped);
        // or into 8 (2): its red byte, one byte a texel (Red Dead Redemption's too).
        const bool four_dest = !depth_source && !wide_source && (source_format == 0 || source_format == 1) &&
                               (dest_format == 3 || dest_format == 4 || dest_format == 5 || dest_format == 10 || dest_format == 15);
        const bool eight_dest = !depth_source && !wide_source && (source_format == 0 || source_format == 1) && dest_format == 2;
        // Or into 2:10:10:10 (7), unsigned normalised: red, green and blue widened to 10 bits, alpha
        // narrowed to 2, one word a texel (Dragon's Dogma's, red and blue swapped).
        const bool ten_dest = !depth_source && !wide_source && (source_format == 0 || source_format == 1) && dest_format == 7 && number == 0;
        if (ten_dest) {
            if (command == 0) return fail(why, why_size, "a raw resolve of an 8:8:8:8 target into 2:10:10:10", info);
            report_unmodelled("xenos draw", "an 8:8:8:8 target resolved into 2:10:10:10: each component rounded to its bits (inferred)", info);
        }
        if (four_dest || eight_dest) {
            if (command == 0) return fail(why, why_size, "a raw resolve of an 8:8:8:8 target into a 16-bit or 8-bit format", info);
            if (four_dest)
                report_unmodelled("xenos draw", "an 8:8:8:8 target resolved into a 16-bit packed format: each component rounded to nearest (no source gives the chip's rounding), by format", dest_format);
            else
                report_unmodelled("xenos draw", "an 8:8:8:8 target resolved into 8: its red byte (red after any red-blue swap; inferred)", info);
        }
        if (!depth_source && !wide_source && !pair_source && !half_dest && !four_dest && !eight_dest && !ten_dest && dest_format != (float_target ? 36u : 6u))
            return fail(why, why_size, float_target ? "a 32-bit float target resolved into a format other than 32-bit float"
                                                    : "a resolve's format other than 8:8:8:8", info);
        if (float_target && ((info >> 24) & 1)) return fail(why, why_size, "a 32-bit float resolve swapping red and blue", info);
        // The number type (bits 13-15): unsigned normalised (0) for 8:8:8:8, float (7) for 32-bit float.
        if (!depth_source && !wide_source && !pair_source && number != (float_target ? 7u : 0u)) return fail(why, why_size, "a resolve's number type", info);
        if (!wide_source && ((info >> 16) & 0x3f)) return fail(why, why_size, "a resolve's exponent bias", info);
        if (((info >> 24) & 3) > 1) return fail(why, why_size, "a resolve's swap", info);
        if ((info & 7) > 3) return fail(why, why_size, "a resolve's 64- or 128-bit endian swap", info);
        const u32 pitch = out.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff, height = (out.reg(CTX::RB_COPY_DEST_PITCH) >> 16) & 0x3fff;
        // A rectangle past the destination's pitch: its texels go where the tiled layout puts them,
        // past the macro tiles of the rectangle's rows (x's macro tile counts on from the row's).
        // BioShock Infinite resolves 16x16 blocks from x = 32 of a 512x16 target into 16x16
        // textures (pitch 32): with the rectangle at the same place in the destination, the base
        // Direct3D gives puts the block one macro tile on (inferred: the texture's address a
        // later fetch reads would settle it). Past its height the same, bands on from the
        // surface's: Ridge Racer 6 resolves 32x32 blocks from (208,312) of a 1440-wide target
        // into 64x40 textures (Xenia's notes give the destination as the source's rectangle at the
        // same place, its address the tiled layout's from the base, its height no bound).
        const u32 aligned_pitch = (pitch + 31) & ~31u;
        const bool past_height = out.rect_y + out.rect_h > ((height + 31) & ~31u);
        if (past_height)
            report_unmodelled("xenos draw", "a resolve rectangle past its destination's height: its texels where the tiled layout puts them, "
                                            "bands on from the surface's (Xenia's notes)");
        // A base off a 4 KB boundary (Just Cause's, 2 KB on): added to each texel's tiled offset, as
        // the renderer and retirement write them (inferred: no source gives the chip's address
        // arithmetic; a texture's base is 4 KB-aligned, so a fetch reads the rectangle shifted).
        if (out.reg(CTX::RB_COPY_DEST_BASE) & 3)
            return fail(why, why_size, "a resolve destination not on a 4-byte boundary", out.reg(CTX::RB_COPY_DEST_BASE));
        if (out.reg(CTX::RB_COPY_DEST_BASE) & 0xfff)
            report_unmodelled("xenos draw", "a resolve destination off a 4 KB boundary: the base added to each texel's tiled offset (inferred), "
                                            "by its offset in the page", out.reg(CTX::RB_COPY_DEST_BASE) & 0xfff);
        // The destination as it is: the rectangle is written into it, the rest kept. Where a
        // pending resolve's store covers it, only a rectangle over the whole surface may go on
        // without it (nothing of the old surface is kept). Its extent: from the base to the end
        // of the rectangle's last 32-row band (each band's bytes follow the one before it), not
        // the surface's height. A tiled resolve gives the whole surface's height and moves the
        // base down by whole bands for each tile: the 17559 kernel resolves a 1280x720 front
        // buffer as three 240-row tiles at bases 224 and 480 rows on, the last at 1fc9d000 with
        // 720 rows from there running past 512 MB. Past the pitch, to its last macro tile.
        // Its texels' size: the destination format's (8 one byte, the 16-bit formats two, 16:16:16:16
        // and 32:32 eight, the rest four).
        const u32 dest_log2 = texel_bytes_log2(dest_format);
        u32 dest_bytes = tiled_bytes_2d(pitch, past_height ? out.rect_y + out.rect_h : std::min(height, out.rect_y + out.rect_h), dest_log2);
        if (out.rect_x + out.rect_w > aligned_pitch) {
            report_unmodelled("xenos draw", "a resolve rectangle past its destination's pitch: its texels where the tiled layout puts them, "
                                            "macro tiles on from its rows' (inferred)");
            const u32 last = ((out.rect_y + out.rect_h - 1) >> 5) * (aligned_pitch >> 5) + ((out.rect_x + out.rect_w - 1) >> 5);
            dest_bytes = std::max(dest_bytes, (last + 1) << (10 + dest_log2));
        } else if (dest_log2 >= 2 && !past_height) {
            // A strip's last band ends with its own last tile (from 4 bytes a texel on, each 32x32 tile's bytes lie together): the
            // whole band from a strip's base runs on past its surface. Far Cry 3's surfaces lie one behind the other: each one's
            // second strip counted as written over the next one's first tiles, and dropped what was pending there.
            const u32 last = ((out.rect_y + out.rect_h - 1) >> 5) * (aligned_pitch >> 5) + ((out.rect_x + out.rect_w - 1) >> 5);
            const u32 written = (last + 1) << (10 + dest_log2), dest = out.reg(CTX::RB_COPY_DEST_BASE);
            static const bool strips = !(test_env("XBOX360_STRIP_PICTURES") && test_env("XBOX360_STRIP_PICTURES")[0] == '0');
            if (strips && written < dest_bytes &&
                std::ranges::any_of(unsettled, [&](const auto &p) { return u64{dest} + written < p.end && u64{dest} + dest_bytes > p.begin; }))
                dest_bytes = written;
        }
        // Into the renderer's GPU copy of its destination too (every kind allowed above): a texture
        // read from it before it is in RAM is decoded there (texture_pending). Over pending
        // resolves' destinations all kept so, their copies are carried on, joined into one (chain);
        // else it starts from the bytes captured here, and only a rectangle over the whole surface
        // may go on past another pending resolve's (nothing of the old surface is kept).
        // One that only touches a pending one's (ends where it begins, or begins where it ends) is
        // carried on with it too: the 17559 kernel resolves a 1280x720 front buffer as three bands,
        // the second's extent ending where the third begins, and a texture over the whole surface
        // (Dishonored reads it every frame) finds it in one copy (2026-12-09).
        const u32 dest = out.reg(CTX::RB_COPY_DEST_BASE);
        // A texture's whole (straddled): its bytes past the rectangle's are carried on, or captured, as any extent's are.
        bool whole_texture = false;
        if (resolves_kept && gpu_memory_on() && !(out.reg(CTX::RB_COPY_DEST_INFO) & 8))
            for (auto &t : straddled)
                if (t.left && t.address == dest && t.pitch == pitch && t.bytes > dest_bytes && u64{dest} + t.bytes <= ram_size)
                    --t.left, dest_bytes = t.bytes, whole_texture = true;
        bool overlapped = false, reached = false, same = true;
        // (And whether every one it reaches is kept, of one region: one copy of the renderer's.)
        bool one = true;
        u32 one_region = 0;
        for (const auto &p : unsettled) {
            const bool over = u64{dest} < p.end && u64{dest} + dest_bytes > p.begin;
            // (Touching one with no copy of the renderer's, a memory export's destination say, there is nothing to carry on: Just
            // Cause 2 exports up to where a target of its is resolved, 4 MB put into RAM each picture for it.)
            if (over || (p.gpu && (u64{dest} == p.end || u64{dest} + dest_bytes == p.begin))) {
                overlapped |= over;
                reached = true;
                same &= p.gpu;
                one &= p.kept && p.gpu && p.region && (!one_region || p.region == one_region);
                one_region = p.region;
            }
        }
        out.gpu_memory = gpu_memory_on();
        out.chain = out.gpu_memory && reached && same;
        if (overlapped && !out.chain && (out.rect_x || out.rect_y || out.rect_w < pitch || out.rect_h < height)) {
            out.needs_settle = true;
            out.needs_settle_why = "a resolve into part of a pending one's destination";
            out.needs_settle_begin = dest, out.needs_settle_end = dest + dest_bytes;
            return true;
        }
        i32 index = 0;
        // A rectangle over every texel its extent holds (from the origin, the pitch wide, to the
        // surface's last row or a band's end): the old bytes are all overwritten, none captured
        // (these had been about half of all the CP copied at BioShock Infinite's title screen,
        // ~1 GB a second).
        // Into a 3D texture's slice (RB_COPY_DEST_INFO bit 3, above): its group of four slices, a
        // quarter of which it writes.
        const bool slice3d = (out.reg(CTX::RB_COPY_DEST_INFO) & 8) != 0;
        if (slice3d) dest_bytes = 16384;
        out.dest_extent = dest_bytes;
        const bool covers = !slice3d && !whole_texture && !out.rect_x && !out.rect_y && out.rect_w >= pitch && out.rect_w <= aligned_pitch &&
                            (out.rect_h >= height || !(out.rect_h & 31)) && u64{dest} + dest_bytes <= ram_size;
        const part_timer timed_dest{out.capture_parts[3]};
        // Carried on in place (dest_left): the one copy it reaches spans its whole extent already. XBOX360_DEST_LEFT=0:
        // its old bytes captured whatever the renderer will do, as before 2026-12-19.
        static const bool leave = !(test_env("XBOX360_DEST_LEFT") && test_env("XBOX360_DEST_LEFT")[0] == '0');
        bool in_place = false;
        if (leave && !covers && !slice3d && resolves_kept && out.chain && one && one_region && u64{dest} + dest_bytes <= ram_size) {
            u64 lo = ~0ull, hi = 0;
            for (const auto &p : unsettled)
                if (p.region == one_region) lo = std::min<u64>(lo, p.begin), hi = std::max<u64>(hi, p.end);
            in_place = lo <= dest && u64{dest} + dest_bytes <= hi;
        }
        if (covers) out.memory.push_back({dest, {}});
        else if (in_place) {
            note_read(dest, dest_bytes); // (a dump's copy of it, as the capture's would have been)
            out.memory.push_back({dest, {}});
            out.dest_left = true;
        } else if (!copy_memory(ram, ram_size, out.reg(CTX::RB_COPY_DEST_BASE), dest_bytes, out, index, "a resolve's destination", why,
                                why_size)) {
            const size_t used = std::strlen(why);
            std::snprintf(why + used, why_size - used, " (pitch %u, height %u, rectangle %u,%u %ux%u, info %08x)", pitch, height,
                          out.rect_x, out.rect_y, out.rect_w, out.rect_h, info);
            return false;
        }
        // A picture kept for texture_links: an 8:8:8:8 target's (its red and blue swapped, where
        // the resolve swaps them, by the view the renderer binds) or a 32-bit float one's.
        // A depth resolve's where the renderer keeps the destination in GPU memory (its encode there writes the picture
        // too: each texel as a 24:8 texture of the bytes decodes it), a 2D destination; XBOX360_DEPTH_PICTURES=0: none
        // (a draw reading it has it decoded from the copy's bytes).
        // Not a 64-bit target's (converted on the CPU).
        // The picture is the destination surface's whole size, each resolve's rectangle at its place (composed links):
        // only where the rectangle lies within it and the surface is no larger than 2560x2560.
        static const bool depth_pictures = !(test_env("XBOX360_DEPTH_PICTURES") && test_env("XBOX360_DEPTH_PICTURES")[0] == '0');
        const bool depth_picture = depth_source && depth_pictures && out.gpu_memory && !(out.reg(CTX::RB_COPY_DEST_INFO) & 8);
        out.strip_of = 0, out.strip_only = false;
        // (None of a 3D texture's slice: only flat textures read pictures. Rise of the Tomb Raider makes its 32x32x32 colour table anew
        // each frame, a resolve a slice, each copied into a picture first.)
        out.keep_picture = !slice3d && (!depth_source || depth_picture) && !wide_source && !pair_source && !half_dest && !four_dest && !eight_dest && height &&
                           out.rect_x + out.rect_w <= pitch && out.rect_y + out.rect_h <= height && u64{pitch} * height <= 2560ull * 2560ull;
    }
    out.what = render_command::kind::resolve;
    recorded = true;
    return true;
}

} // namespace

// Parsed shaders by their words: Direct3D loads the same few again and again (IM_LOAD at each
// change), and parsing each anew had been ~9% of the CP's thread at BioShock Infinite's title
// screen. Shared, never changed once loaded; up to 8,192 kept (all dropped past that).
// Only the machine's threads load here: what they drop is freed on them, and in the VM a block a
// host thread allocated cannot be (its heap's memory is not mapped there: the device thread's free
// of a shader pack thread's shader at the clear past 8,192 was a data abort in mimalloc's delayed
// free, Dishonored's first loading screen). A host thread parses its own (parse_shader).
u64 shader_hash(bool pixel, std::span<const u32> words) {
    u64 h = 0xcbf29ce484222325ull ^ pixel;
    for (u32 w : words) h = (h ^ w) * 0x100000001b3ull;
    return h;
}
std::shared_ptr<shader> parse_shader(bool pixel, std::vector<u32> words) {
    auto s = std::make_shared<shader>();
    s->pixel = pixel;
    s->words = std::move(words);
    s->hash = shader_hash(pixel, s->words);
    s->parsed = UCODE::parse(s->words, pixel, s->program, s->refused, sizeof s->refused);
    if (s->parsed && !pixel) s->layout = UCODE::open_layout_of(s->words, s->program);
    if (s->parsed)
        for (size_t n = 0; n < s->program.steps.size(); ++n) {
            const auto &st = s->program.steps[n];
            if (st.what == UCODE::step::kind::vertex_fetch) {
                const auto &f = st.vfetch;
                s->vertex_steps.push_back(static_cast<u16>(n));
                if (f.slot < 96) s->fetch_parts |= 1u << 2 * f.slot / command_registers::FETCH_PART;
                s->vertex_reads.push_back({st.guard, f.offset, f.stride, f.format, f.exp_adjust, f.slot});
            }
            if (st.what == UCODE::step::kind::texture_fetch) {
                s->texture_steps.push_back(static_cast<u16>(n));
                if (st.tfetch.slot < 32)
                    s->fetch_parts |= 1u << 6 * st.tfetch.slot / command_registers::FETCH_PART | 1u << (6 * st.tfetch.slot + 5) / command_registers::FETCH_PART;
                s->texture_reads.push_back({st.guard, static_cast<u8>(st.tfetch.slot), static_cast<u8>(st.tfetch.dimension), st.tfetch.query});
            }
            if (st.what == UCODE::step::kind::alu && st.op.exporting && (st.op.vector_mask | st.op.scalar_mask)) s->colour_writes.push_back({st.guard, st.op.vector_dest});
            if (st.what == UCODE::step::kind::alu && st.op.exporting && (st.op.vector_mask | st.op.scalar_mask)) s->colour_steps.push_back(static_cast<u16>(n));
            if (st.what == UCODE::step::kind::texture_fetch && st.tfetch.query == 0 && st.tfetch.slot < 32) s->fetch_slots |= 1u << st.tfetch.slot;
            else if (st.what == UCODE::step::kind::alu) {
                s->kills |= UCODE::vector_kills(st.op.vector_op) || UCODE::scalar_kills(st.op.scalar_op);
                for (const auto *o : {&st.op.src[0], &st.op.src[1], &st.op.src[2], &st.op.scalar_a, &st.op.scalar_b})
                    if (!o->temporary) {
                        s->constants = std::max(s->constants, o->relative || o->loop_relative ? 256u : std::min(o->index, 255u) + 1);
                        if (o->relative || o->loop_relative) s->constants_read.fill(~0ull);
                        else s->constants_read[std::min(o->index, 255u) >> 6] |= u64{1} << (std::min(o->index, 255u) & 63);
                    }
            }
        }
    for (u32 slot = 0; slot < 32; ++slot)
        if (s->program.slot_filters[slot]) s->filter_slots |= 1u << slot;
    for (u32 i = 0; i < s->constants;) {
        if (!(s->constants_read[i >> 6] >> (i & 63) & 1)) {
            ++i;
            continue;
        }
        const u32 first = i;
        while (i < s->constants && (s->constants_read[i >> 6] >> (i & 63) & 1)) ++i;
        s->constant_runs.emplace_back(static_cast<u16>(first), static_cast<u16>(i - first));
    }
    std::array<u8, 256> named{}; // a bit a component
    const auto name = [&](const UCODE::alu::source &o, u32 lanes) {
        if (o.temporary || o.relative || o.loop_relative) return;
        for (u32 i = 0; i < 4; ++i)
            if ((lanes >> i) & 1) named[std::min(o.index, 255u)] |= static_cast<u8>(1u << (o.swizzle[i] & 3));
    };
    if (s->parsed)
        for (const auto &st : s->program.steps) {
            if (st.what != UCODE::step::kind::alu) continue;
            const auto &a = st.op;
            const u32 sources = UCODE::vector_sources(a.vector_op);
            const bool by_component = a.vector_op <= UCODE::V_CND_GT;
            const u32 lanes = by_component ? a.vector_mask : a.vector_op == UCODE::V_DP3 ? 7u : a.vector_op == UCODE::V_DP2ADD ? 3u : 0xfu;
            for (u32 k = 0; k < sources; ++k) name(a.src[k], a.vector_op == UCODE::V_DP2ADD && k == 2 ? 1u : lanes);
            if (a.scalar_op == UCODE::S_RETAIN_PREV) continue;
            if (a.scalar_operands >= 1) name(a.scalar_a, 1u << a.scalar_a.component);
            if (a.scalar_operands >= 2) name(a.scalar_b, 1u << a.scalar_b.component);
        }
    u32 at = 0;
    for (const auto &[first, count] : s->constant_runs)
        for (u32 i = 0; i < 4u * count; ++i, ++at)
            if ((named[first + i / 4] >> (i & 3)) & 1) s->constant_words.push_back(static_cast<u16>(at));
    return s;
}
strip_place place_strip(std::span<const pending_surface> pending, const pending_surface &p) {
    // A tiled surface of 4-byte texels lies in memory by whole 32x32 tiles of 4 KB, row by row, and a texel's place in its tile
    // hangs on its x and y within the tile alone: an address whole tiles past a surface's is its texel (32 * tx, 32 * ty).
    strip_place at;
    if (!p.picture || !p.pitch) return at;
    const u32 across = (p.pitch + 31) / 32;
    for (const auto &q : pending) {
        if (!q.picture || q.hollow || q.begin >= p.begin || q.pitch != p.pitch || q.endian != p.endian || q.is_float != p.is_float || q.depth != p.depth ||
            q.swap != p.swap || q.source != p.source || ((p.begin - q.begin) & 4095) || (at.of && q.begin >= at.of - 1))
            continue;
        const u32 tiles = (p.begin - q.begin) >> 12, x = tiles % across * 32, y = tiles / across * 32;
        if (x + p.rect_x + p.rect_w <= q.pitch && y + p.rect_y + p.rect_h <= q.height) at = {q.begin + 1, x, y};
    }
    return at;
}

static void add_rect(pending_surface &to, u32 x, u32 y, u32 w, u32 h, u32 end) {
    // One within another adds nothing, and those within it go: a game that resolves a whole surface and then small parts of it again,
    // more of them than the list holds, had the whole one dropped as the oldest, and its texture made from the bytes (Far Cry 3).
    const auto within = [](const std::array<u16, 4> &a, const std::array<u16, 4> &b) {
        return a[0] >= b[0] && a[1] >= b[1] && a[0] + a[2] <= b[0] + b[2] && a[1] + a[3] <= b[1] + b[3];
    };
    const std::array<u16, 4> own{static_cast<u16>(x), static_cast<u16>(y), static_cast<u16>(w), static_cast<u16>(h)};
    to.rects_end = std::max(to.rects_end, end);
    if (std::any_of(to.rects.begin(), to.rects.begin() + to.rects_n, [&](const auto &r) { return within(own, r); })) return;
    to.rects_n = static_cast<u8>(std::remove_if(to.rects.begin(), to.rects.begin() + to.rects_n, [&](const auto &r) { return within(r, own); }) - to.rects.begin());
    if (to.rects_n == to.rects.size()) {
        std::copy(to.rects.begin() + 1, to.rects.end(), to.rects.begin());
        --to.rects_n;
    }
    to.rects[to.rects_n++] = own;
}

static void drop_rects(pending_surface &q, u32 begin, u32 end) {
    if (q.begin < end && q.rects_end > begin) q.rects_n = 0, q.rects_end = 0;
}

void note_rects(std::vector<pending_surface> &pending, pending_surface &p, const strip_place &strip) {
    // The end of the rectangle's last tile, of 4 KB: `end` may be its whole last band's.
    const u32 written = p.begin + ((((p.rect_y + p.rect_h - 1) >> 5) * ((p.pitch + 31) / 32) + ((p.rect_x + p.rect_w - 1) >> 5) + 1) << 12);
    const auto one_picture = [&](const pending_surface &q) {
        return p.picture && q.picture && q.begin == p.begin && q.pitch == p.pitch && q.height == p.height && q.endian == p.endian &&
               q.is_float == p.is_float && q.depth == p.depth && q.swap == p.swap;
    };
    pending_surface *prior = nullptr, *whole = nullptr;
    for (auto &q : pending) {
        if (q.begin == p.begin) prior = &q;
        if (strip.of && q.begin == strip.of - 1) whole = q.picture && !q.hollow ? &q : nullptr;
    }
    for (auto &q : pending)
        if (&q != whole && !one_picture(q)) drop_rects(q, p.begin, p.end);
    if (whole) {
        add_rect(*whole, strip.x + p.rect_x, strip.y + p.rect_y, p.rect_w, p.rect_h, written);
        whole->unlike |= p.unlike;
    }
    p.rects_n = 0, p.rects_end = 0;
    if (prior && one_picture(*prior)) p.rects = prior->rects, p.rects_n = prior->rects_n, p.rects_end = prior->rects_end, p.unlike |= prior->unlike, p.mixed |= prior->mixed;
    if (p.picture) add_rect(p, p.rect_x, p.rect_y, p.rect_w, p.rect_h, written);
}

void written_over(std::vector<pending_surface> &pending, u32 begin, u32 end) {
    for (auto &q : pending) drop_rects(q, begin, end);
}

bool rects_cover(const pending_surface &q, u32 width, u32 height) {
    // Their union over [0, width) x [0, height): each cell between their edges covered.
    std::array<u32, 18> xs{}, ys{};
    u32 nx = 0, ny = 0;
    xs[nx++] = 0, xs[nx++] = width, ys[ny++] = 0, ys[ny++] = height;
    for (u32 i = 0; i < q.rects_n; ++i) {
        const auto &r = q.rects[i];
        xs[nx++] = std::min<u32>(r[0], width), xs[nx++] = std::min<u32>(r[0] + r[2], width);
        ys[ny++] = std::min<u32>(r[1], height), ys[ny++] = std::min<u32>(r[1] + r[3], height);
    }
    std::sort(xs.begin(), xs.begin() + nx);
    std::sort(ys.begin(), ys.begin() + ny);
    for (u32 i = 0; i + 1 < nx; ++i) {
        if (xs[i] == xs[i + 1]) continue;
        for (u32 j = 0; j + 1 < ny; ++j) {
            if (ys[j] == ys[j + 1]) continue;
            const u32 cx = xs[i], cy = ys[j];
            if (std::none_of(q.rects.begin(), q.rects.begin() + q.rects_n, [&](const auto &r) {
                    return cx >= r[0] && cx < u32{r[0]} + r[2] && cy >= r[1] && cy < u32{r[1]} + r[3];
                }))
                return false;
        }
    }
    return true;
}

bool rest_is_anothers(std::span<const pending_surface> pending, const pending_surface &q) {
    if (q.mixed || !q.pitch || !q.height) return false;
    const auto tiles = [](const pending_surface &p) { return u64{(p.pitch + 31) / 32} * ((p.height + 31) / 32); }; // (4 KB each, of 4-byte texels)
    const u64 end = q.begin + (tiles(q) << 12);
    const pending_surface *under = nullptr;
    for (const auto &p : pending)
        if (p.begin != q.begin && p.begin < end && p.end > q.begin && (!under || p.serial > under->serial)) under = &p;
    if (!under || under->hollow || under->exported || under->mixed || under->serial >= q.serial || under->begin >= q.begin || under->end < end) return false;
    const pending_surface &u = *under;
    return !u.rect_x && !u.rect_y && u.rect_w >= u.pitch && u.rect_h >= u.height && (u.pitch != q.pitch || u.end - u.begin != tiles(u) << 12);
}

std::shared_ptr<shader> load_shader(bool pixel, std::vector<u32> words) {
    const u64 h = shader_hash(pixel, words);
    static std::mutex lock;
    static std::unordered_multimap<u64, std::shared_ptr<shader>> parsed;
    {
        const std::lock_guard held(lock);
        const auto [from, to] = parsed.equal_range(h);
        for (auto it = from; it != to; ++it)
            if (it->second->pixel == pixel && it->second->words == words) return it->second;
    }
    auto s = parse_shader(pixel, std::move(words));
    const std::lock_guard held(lock);
    if (parsed.size() >= 8192) parsed.clear();
    parsed.emplace(h, s);
    return s;
}

bool capture_export(const u32 *file, const u8 *ram, u64 ram_size, const std::shared_ptr<const shader> &vs, u32 initiator, u32 begin,
                    u32 bytes, std::vector<u32> indices, render_command &out, char *why, size_t why_size,
                    const pending_list *pending, bool keep) {
    out.reset();
    unsettled_list = pending;
    unsettled = pending ? pending->all() : std::span<const pending_surface>{};
    note_unkept(); // (it had read the last draw capture's: stale where a resolve was recorded since)
    note_unkept();
    held_textures = nullptr;
    out.what = render_command::kind::memory_export;
    out.initiator = initiator;
    out.take_context(file);
    out.take_constants(file, vs.get(), nullptr);
    out.fetch_taken = render_command::ALL_FETCH_PARTS;
    out.take_fetch(file, out.fetch_taken);
    std::copy_n(file + UCODE::LOOP_BASE, UCODE::LOOP_COUNT, out.loops.begin());
    if (!shader_usable(vs, "vertex", why, why_size)) return false;
    out.vs = vs;
    out.vs_met = vs->met(file + UCODE::BOOL_BASE);
    if (!copy_vertices(*vs, out.vs_met, nullptr, 0, ram, ram_size, out, why, why_size)) return false;
    if (!out.needs_settle && !copy_textures(*vs, out.vs_met, ram, ram_size, out, why, why_size)) return false;
    if (out.needs_settle) return true;
    // Kept: carried on from the kept resolves it overlaps or touches, as a resolve is; its old bytes theirs where they hold
    // them all, else RAM's with theirs over them. (Its place in their copy is a storage buffer's offset: up to 256 bytes' multiple.)
    if (keep && gpu_memory_on() && resolves_kept && std::ranges::all_of(slims(), [&](const pending_list::slim &p) {
            if (p.gpu && (p.begin & 0xff)) return false;
            return begin >= p.end || u64{begin} + bytes <= p.begin || (p.kept && p.gpu && p.region);
        })) {
        i32 index = static_cast<i32>(out.memory.size());
        if (in_one_copy(begin, bytes)) {
            note_read(begin, bytes);
            out.memory.push_back({begin, {}});
            out.dest_left = true;
        } else if (!copy_memory(ram, ram_size, begin, bytes, out, index, "a memory export's destination", why, why_size)) return false;
        out.gpu_memory = out.chain = true;
        out.dest_extent = bytes;
        out.export_memory = index;
        out.export_begin = begin;
        out.export_bytes = bytes;
        out.rare_to_set().export_indices = std::move(indices);
        return true;
    }
    if (overlaps_pending(begin, bytes) && !note_export_reads(begin, bytes, -1, out)) {
        out.needs_settle = true;
        out.needs_settle_why = "a memory export's destination in a pending resolve";
        out.needs_settle_begin = begin, out.needs_settle_end = begin + bytes;
        return true;
    }
    i32 index = 0;
    if (!copy_memory(ram, ram_size, begin, bytes, out, index, "a memory export's destination", why, why_size)) return false;
    out.export_memory = index;
    out.export_begin = begin;
    out.export_bytes = bytes;
    out.rare_to_set().export_indices = std::move(indices);
    return true;
}

bool capture(const u32 *file, const u8 *ram, u64 ram_size, const std::shared_ptr<const shader> &vs,
             const std::shared_ptr<const shader> &ps, u32 initiator, u32 dma_base, u32 dma_size, render_command &out,
             bool &recorded, char *why, size_t why_size, const pending_list *pending, texture_index *textures) {
    recorded = false;
    const u64 setup_from = part_ticks();
    out.reset();
    unsettled_list = pending;
    capture_file = file, capture_dma_base = dma_base, capture_dma_size = dma_size;
    unsettled = pending ? pending->all() : std::span<const pending_surface>{};
    note_unkept();
    held_textures = textures;
    if (textures) textures->added.clear(), textures->buffers_added.clear();
    out.initiator = initiator;
    out.take_context(file);
    // An index buffer's key's seed: its bytes, and how they are read.
    const auto index_seed = [&](u32 bytes) {
        const bool restart = (out.reg(CTX::PA_SU_SC_MODE_CNTL) >> 21) & 1;
        const u32 how[4] = {bytes, (initiator >> 11) & 1, (dma_size >> 30) & 3, restart ? out.reg(CTX::VGT_MULTI_PRIM_IB_RESET_INDX) & 0xffffff : 0xffffffffu};
        return XXH3_64bits(how, sizeof how) ^ 0x494E444558425546ull; // "INDEXBUF"
    };
    if (textures && ((initiator >> 6) & 3) == SOURCE_DMA) {
        const bool wide = (initiator >> 11) & 1;
        const u32 bytes = (initiator >> 16) * (wide ? 4u : 2u);
        region_ahead(*textures, dma_base & ~(wide ? 3u : 1u), bytes, index_seed(bytes));
    }
    // A colour target in format 0xA (Xenia's k_2_10_10_10_AS_10_10_10_10: 2:10:10:10 unsigned
    // normalised, the same bits, filtered at 10 bits; Halo 3's): kept as format 2 in the command, so
    // the renderer and resolves take it as that target. A shared EDRAM's bits are the same.
    for (u32 i = 0; i < 4; ++i) {
        u32 &info = out.reg_of(CTX::color_info(i));
        if (((info >> 16) & 0xf) == 0xa) {
            report_unmodelled("xenos draw", "a 2:10:10:10 \"as 10:10:10:10\" target (0xA): taken as 2:10:10:10 (2)", info);
            info = (info & ~(0xfu << 16)) | (2u << 16);
        }
    }
    {
        // A draw's shaders' own; anything else reads a resolve's or a clear's rectangle by whichever slots it likes.
        const u32 mode = file[CTX::RB_MODECONTROL] & 7;
        out.fetch_taken = vs && ps && (mode == MODE_COLOR_DEPTH || mode == MODE_DEPTH) ? vs->fetch_parts | ps->fetch_parts : render_command::ALL_FETCH_PARTS;
        out.take_fetch(file, out.fetch_taken);
    }
    type_texture_constants(out.fetch.data(), vs, file);
    type_texture_constants(out.fetch.data(), ps, file);
    out.capture_parts[4] += static_cast<u32>(part_ticks() - setup_from);
    // XBOX360_DEBUG_ONE_TEXTURE=address[,address...] (a debugging aid): a texture whose base is one
    // of these (dword 1 bits 12-31) reads 1 in every component (its swizzle's selectors all 5).
    static const std::vector<u32> one_textures = [] {
        std::vector<u32> v;
        if (const char *e = test_env("XBOX360_DEBUG_ONE_TEXTURE"))
            for (const char *p = e; *p;) {
                char *end{};
                v.push_back(static_cast<u32>(std::strtoul(p, &end, 16)) & ~0xfffu);
                if (end == p) break;
                p = *end == ',' ? end + 1 : end;
            }
        return v;
    }();
    // XBOX360_DEBUG_SWIZZLE=address:swizzle (a debugging aid): that texture's swizzle (dword 3 bits
    // 1-12, three bits a component: 0-3 x-w, 4 zero, 5 one) replaced, hex.
    static const std::pair<u32, u32> swizzle_override = [] {
        std::pair<u32, u32> r{0, 0};
        if (const char *e = test_env("XBOX360_DEBUG_SWIZZLE")) {
            char *colon{};
            r.first = static_cast<u32>(std::strtoul(e, &colon, 16)) & ~0xfffu;
            if (colon && *colon == ':') r.second = static_cast<u32>(std::strtoul(colon + 1, nullptr, 16)) & 0xfff;
        }
        return r;
    }();
    if (swizzle_override.first)
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) == 2 && (c[1] & 0x3fu) == 6 && (c[1] & ~0xfffu) == swizzle_override.first) c[3] = (c[3] & ~(0xfffu << 1)) | (swizzle_override.second << 1);
        }
    // XBOX360_DEBUG_SIGNS=address:signs (a debugging aid): that texture's component signs (dword 0
    // bits 2-9, two bits a component from x: 0 unsigned, 1 signed, 2 unsigned biased, 3 gamma)
    // replaced, hex: 55 all signed.
    static const std::pair<u32, u32> signs_override = [] {
        std::pair<u32, u32> r{0, 0};
        if (const char *e = test_env("XBOX360_DEBUG_SIGNS")) {
            char *colon{};
            r.first = static_cast<u32>(std::strtoul(e, &colon, 16)) & ~0xfffu;
            if (colon && *colon == ':') r.second = static_cast<u32>(std::strtoul(colon + 1, nullptr, 16)) & 0xff;
        }
        return r;
    }();
    if (signs_override.first)
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) == 2 && (c[1] & ~0xfffu) == signs_override.first) c[0] = (c[0] & ~(0xffu << 2)) | (signs_override.second << 2);
        }
    // XBOX360_DEBUG_ZERO=f3c,d3,... (a debugging aid): textures of a format (fNN, hex) or dimension
    // (dN) read as zeros (unsigned, the swizzle all zero): a normal map flat, a reflection gone.
    static const std::vector<u32> zero_kinds = [] {
        std::vector<u32> v;
        if (const char *e = test_env("XBOX360_DEBUG_ZERO"))
            for (const char *p = e; *p;) {
                char *end{};
                const char kind = *p++;
                const u32 n = static_cast<u32>(std::strtoul(p, &end, 16));
                if (end == p || (kind != 'f' && kind != 'd')) break;
                v.push_back((kind == 'd' ? 0x100u : 0u) | n);
                p = *end == ',' ? end + 1 : end;
            }
        return v;
    }();
    if (!zero_kinds.empty())
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) != 2) continue;
            const u32 f = c[1] & 0x3f, d = 0x100u | ((c[5] >> 9) & 3);
            if (std::find(zero_kinds.begin(), zero_kinds.end(), f) == zero_kinds.end() &&
                std::find(zero_kinds.begin(), zero_kinds.end(), d) == zero_kinds.end())
                continue;
            c[0] &= ~(0xffu << 2);
            c[3] = (c[3] & ~(0xfffu << 1)) | (0x924u << 1);
        }
    if (!one_textures.empty())
        for (u32 slot = 0; slot < 32; ++slot) {
            u32 *c = &out.fetch[6 * slot];
            if ((c[0] & 3) == 2 && std::find(one_textures.begin(), one_textures.end(), c[1] & ~0xfffu) != one_textures.end())
                c[3] = (c[3] & ~(0xfffu << 1)) | (0xb6du << 1);
        }
    // The "as 16:16:16:16" formats (0x32-0x35) stay as they are: the renderer decodes them to 16-bit
    // texels and filters those (texture_as16). Unsigned, biased and gamma components keep that
    // precision (xenos_texel_signs converts the filtered value itself); signed ones and the integer
    // number format are taken from the filtered value rounded to a byte, as the 8-bit formats' are.
    for (u32 left = (vs ? vs->fetch_slots : 0) | (ps ? ps->fetch_slots : 0); left; left &= left - 1) {
        const u32 *c = &out.fetch[6 * static_cast<u32>(std::countr_zero(left))];
        if ((c[0] & 3) != 2 || !texture_as16(c[1] & 0x3f)) continue;
        bool rounded = c[3] & 1;
        for (u32 k = 0; k < 4; ++k) rounded |= ((c[0] >> (2 + 2 * k)) & 3) == 1;
        if (rounded)
            report_unmodelled("xenos draw", "an \"as 16:16:16:16\" texture's signed components or integer number format: from the "
                                            "filtered value rounded to a byte (its other components filtered at 16 bits)", (c[0] >> 2) & 0xff);
    }
    std::copy_n(file + UCODE::LOOP_BASE, UCODE::LOOP_COUNT, out.loops.begin());
    const u32 mode = out.reg(CTX::RB_MODECONTROL) & 7;
    const u32 source = (initiator >> 6) & 3;
    if (source != SOURCE_AUTO_INDEX && source != SOURCE_DMA) return fail(why, why_size, "a draw's indices from the packet", initiator);
    if (mode == MODE_COLOR_DEPTH || mode == MODE_DEPTH) {
        // Depth only (a Z pass): no colour target written whatever RB_COLOR_MASK says (Xenia's
        // GetNormalizedColorMask gives none outside colour-and-depth); the pixel shader runs only
        // for a depth it exports, its kills not discarding (the renderer's recipe_of: Mass Effect's
        // occlusion query boxes end in Direct3D's alpha test, which would kill them all).
        // Nor is its colour alpha-tested (RB_COLORCONTROL's bit 3 cleared in the command): Ridge
        // Racer 6 clears its scene's depth with a depth-only rectangle whose alpha test (greater)
        // its colour, -0.0 words, would fail everywhere (inferred: its scene draws test against
        // that clear; Xenia keeps no pixel shader in this mode unless it writes depth).
        if (mode == MODE_DEPTH) {
            out.reg_of(CTX::RB_COLOR_MASK) = 0;
            out.reg_of(CTX::RB_COLORCONTROL) &= ~0x8u;
        }
        if (!(out.reg(CTX::RB_COLOR_MASK) & 0xffff) && !(out.reg(CTX::RB_DEPTHCONTROL) & 3)) return true; // nothing written
        if (!shader_usable(vs, "vertex", why, why_size) || !shader_usable(ps, "pixel", why, why_size)) return false;
        out.vs = vs;
        out.ps = ps;
        out.vs_met = vs->met(file + UCODE::BOOL_BASE);
        out.ps_met = ps->met(file + UCODE::BOOL_BASE);
        // The shaders' own texture filters (UCODE::program::slot_filters) in place of their fetch
        // constants' (the pixel shader's where both fetch a slot).
        for (u32 left = ps->filter_slots | vs->filter_slots; left; left &= left - 1) {
            const u32 slot = static_cast<u32>(std::countr_zero(left));
            const u16 f = ps->program.slot_filters[slot] ? ps->program.slot_filters[slot] : vs->program.slot_filters[slot];
            u32 *c = &out.fetch[6 * slot];
            if (f && (c[0] & 3) == 2) UCODE::apply_fetch_filters(c, f);
        }
        if (textures && !textures->known.empty()) // (copy_textures's records)
            for (const shader *s : {ps.get(), vs.get()})
                for (const auto &t : s->texture_reads) __builtin_prefetch(&textures->known_at(&out.fetch[6 * t.slot], t.dimension));
        // A render target counts only where the pixel shader writes its colour (Xenia's
        // GetNormalizedColorMask): Direct3D leaves RB_COLOR_MASK at 0xFFFF with one target bound.
        // The command keeps the normalised mask in RB_COLOR_MASK's place.
        u32 written = 0;
        for (const auto &w : ps->colour_writes)
            if (shader::runs(w.guard, out.ps_met)) written |= 0xfu << (4 * w.target);
        out.reg_of(CTX::RB_COLOR_MASK) &= written;
        {
            const part_timer timed{out.capture_parts[5]};
            out.take_constants(file, vs.get(), ps.get());
        }
        if (source == SOURCE_DMA) {
            // Indices from memory (Xenia's reading of VGT_DMA_BASE and VGT_DMA_SIZE): the count
            // the initiator gives, at 16 or 32 bits (bit 11), swapped by VGT_DMA_SIZE's bits 30-31.
            if ((initiator & 0x3f) == 8) return fail(why, why_size, "an indexed rectangle list", initiator);
            out.index_32 = (initiator >> 11) & 1;
            out.index_endian = dma_size >> 30;
            const u32 bytes = (initiator >> 16) * (out.index_32 ? 4u : 2u);
            if ((dma_size & 0xffffff) < (initiator >> 16)) return fail(why, why_size, "an index buffer shorter than its draw", dma_size);
            if (overlaps_pending(dma_base & ~(out.index_32 ? 3u : 1u), bytes)) {
                out.needs_settle = true;
                out.needs_settle_why = "an index buffer in a pending resolve";
                out.needs_settle_begin = dma_base & ~(out.index_32 ? 3u : 1u), out.needs_settle_end = out.needs_settle_begin + bytes;
                return true;
            }
            const part_timer timed{out.capture_parts[2]};
            const u32 at = dma_base & ~(out.index_32 ? 3u : 1u);
            // Kept by the renderer as vertex buffers are (texture_index's held_buffers): copied only where it lacks
            // them, from their second sight. Not a quad list's (the renderer makes its triangles' indices of them).
            // XBOX360_KEEP_INDICES=0: copied for every draw, as before 2026-12-19.
            static const bool keep_indices = !(test_env("XBOX360_KEEP_INDICES") && test_env("XBOX360_KEEP_INDICES")[0] == '0');
            if (texture_index *idx = held_textures; keep_indices && idx && bytes && (initiator & 0x3f) != 13 && u64{at} + bytes <= ram_size) {
                texture_index::recent_key *region = nullptr;
                const u64 key = kept_region_key(*idx, idx->buffer_run, ram, ram_size, at, bytes, index_seed(bytes), "an index buffer",
                                                idx->buffers_kept, idx->buffers_hashed, &region);
                if (auto *const have = idx->held_of(idx->held_buffers, key, region)) {
                    out.index_key = key;
                    out.index_least = have->least, out.index_most = have->most;
                    idx->touch_buffer(*have);
                } else {
                    if (!copy_memory(ram, ram_size, at, bytes, out, out.indices, "an index buffer", why, why_size)) return false;
                    if (seen_before(*idx, key)) {
                        index_extent(out, out.index_least, out.index_most);
                        out.index_key = key;
                        auto &entry = hold_buffer(*idx, key, bytes);
                        entry.least = out.index_least, entry.most = out.index_most;
                    }
                }
            } else if (!copy_memory(ram, ram_size, at, bytes, out, out.indices, "an index buffer", why, why_size))
                return false;
        }
        const part_timer timed{out.capture_parts[6]};
        return capture_draw(ram, ram_size, out, recorded, why, why_size);
    }
    if (mode == MODE_COPY) {
        if (!shader_usable(vs, "vertex", why, why_size)) return false;
        out.vs = vs;
        out.vs_met = vs->met(file + UCODE::BOOL_BASE);
        return capture_resolve(ram, ram_size, out, recorded, why, why_size);
    }
    return fail(why, why_size, "a draw in an EDRAM mode other than colour-and-depth, depth and copy", out.reg(CTX::RB_MODECONTROL));
}

long captured_draws() { return extent_draw; }
void dump_draws_from(long draw) { target_dump_base = draw; }

} // namespace XBOX360::XENOS
