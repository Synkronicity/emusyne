#include <algorithm>
#include <bit>
#include <cctype>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <map>
#include <set>
#include <mutex>
#include <string>

#define XXH_INLINE_ALL
#include "helpers/emu_rdtsc.h"
#include "xenos_texture.h"
#include "vendor/xxhash/xxhash.h"
#include "helpers/ram_write_log.h"
#include "component/gpu/coherence/source_check.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xenos_cp.h"
#include "xenos_dump.h"
#include "xenos_export.h"

namespace XBOX360::XENOS {

namespace {

// PM4 type-3 opcodes (Xenia's xenos.h names, after AMD's).
enum : u32 {
    ME_INIT = 0x48, NOP = 0x10, INDIRECT_BUFFER = 0x3f, INDIRECT_BUFFER_PFD = 0x37, WAIT_FOR_IDLE = 0x26,
    WAIT_REG_MEM = 0x3c, REG_RMW = 0x21, REG_TO_MEM = 0x3e, MEM_WRITE = 0x3d, COND_WRITE = 0x45,
    EVENT_WRITE = 0x46, EVENT_WRITE_SHD = 0x58, EVENT_WRITE_EXT = 0x5a, EVENT_WRITE_ZPD = 0x5b,
    DRAW_INDX = 0x22, DRAW_INDX_2 = 0x36, VIZ_QUERY = 0x23, SET_CONSTANT = 0x2d, SET_CONSTANT2 = 0x55,
    SET_SHADER_CONSTANTS = 0x56, LOAD_ALU_CONSTANT = 0x2f, IM_LOAD = 0x27, IM_LOAD_IMMEDIATE = 0x2b,
    INVALIDATE_STATE = 0x3b, CONTEXT_UPDATE = 0x5e, INTERRUPT = 0x54, SET_BIN_MASK = 0x50, SET_BIN_SELECT = 0x51,
    SET_BIN_MASK_LO = 0x60, SET_BIN_MASK_HI = 0x61, SET_BIN_SELECT_LO = 0x62, SET_BIN_SELECT_HI = 0x63,
};

// An endian mode's swap (Xenia's GpuSwap).
u32 gpu_swap(u32 v, u32 mode) {
    switch (mode & 3) {
        case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
        case 2: return std::byteswap(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

// SET_CONSTANT's and LOAD_ALU_CONSTANT's types: where each starts in the register file.
bool constant_base(u32 type, u32 &base) {
    static constexpr u32 bases[] = {0x4000, 0x4800, 0x4900, 0x4908, 0x2000}; // ALU, fetch, bool, loop, registers
    if (type >= 5) return false;
    base = bases[type];
    return true;
}

} // namespace

// (A replay's command processor is never reset: it asks for this itself.)
void core::read_keep_budget() {
    keep_budget = u64{test_env("XBOX360_KEEP_MB") ? static_cast<u64>(std::strtoull(test_env("XBOX360_KEEP_MB"), nullptr, 10)) : 256} << 20;
}

void core::reset() {
    file.fill(0);
    rb_base = rb_cntl = rb_rptr_addr = rb_wptr_delay = rptr = wptr = rb_rptr_wr = 0;
    me_cntl = REG::ME_CNTL_HALT;
    scratch_umsk = scratch_addr = 0;
    cpu_int_status = cpu_int_cntl = 0;
    bin_mask = bin_select = ~0ull;
    // Resolves kept on the GPU: into RAM, as the hardware's RAM holds them through a reset (and
    // the renderer's copies let go, so none stands for RAM after it).
    if (renderer.release_kept) {
        char failed[200] = {};
        u32 b = 0, e = 0;
        if (!renderer.release_kept(renderer.context, 0, ~0u, &b, &e, failed, sizeof failed))
            std::fprintf(stderr, "[xenos CP] at a reset, kept resolves not put into RAM: %s\n", failed);
    }
    if (port.kept_pages) port.kept_pages(port.context, 0, static_cast<u32>(std::min<u64>(port.ram_size, 0xffffffffu)), false);
    pending.clear();
    taken_back = {};
    late_interrupts.clear();
    late_writes.clear();
    pending_job = handed_job = ram_job = data_job = sync_job = 0;
    jobs_unsettled = false;
    textures = {};
    batch_resolves = false;
    zpd_count = zpd_draws = 0;
    zpd_open = zpd_missed = zpd_unhanded = false;
    zpd_waiting.clear(), zpd_lines = {};
    resolve_trace = test_env("XBOX360_RESOLVE_TRACE") != nullptr;
    keep_resolves = !(test_env("XBOX360_RESOLVE_READBACK") && test_env("XBOX360_RESOLVE_READBACK")[0] == '1');
    keep_paused = false;
    read_keep_budget();
    keep_over_budget = false;
    draw_trace = resolve_trace && (test_env("XBOX360_RESOLVE_TRACE")[0] == '2' || test_env("XBOX360_RESOLVE_TRACE")[0] == '3');
    waiting = false;
    posted.store(false, std::memory_order_relaxed);
    posted_wptr.store(0, std::memory_order_relaxed);
    run_owed = false;
    loaded = {};
    held_ib = {};
    ib_held = false;
    commands.clear();
}

// RAM's 512 MB are GPU addresses 0 up. An address in the memory hub's PG or WRITEBACK aperture (set
// by Direct3D through the ring, REG::PG_START) is taken as its low 29 bits, as Xenia takes every GPU
// address (its TranslatePhysical): no source says where those apertures lead. 1888's bootanim writes
// a fence into the WRITEBACK aperture (C0000282), which lands so at 0x280, a gap between the
// hypervisor's interrupt vectors that nothing else uses.
bool core::physical(u32 address, u32 &at, char *why, size_t why_size) const {
    const u32 a = address & ~3u;
    if (port.ram && u64{a} + 4 <= port.ram_size) {
        at = a;
        return true;
    }
    const auto in = [&](u32 start, u32 size) { return file[size] && a >= file[start] && u64{a} + 4 <= u64{file[start]} + file[size]; };
    if (port.ram && (in(REG::PG_START, REG::PG_SIZE) || in(REG::WRITEBACK_START, REG::WRITEBACK_SIZE)) &&
        u64{a & 0x1fffffffu} + 4 <= port.ram_size) {
        report_unmodelled("xenos CP", "an address in the memory hub's PG or WRITEBACK aperture: its low 29 bits (Xenia's rule, inferred)");
        at = a & 0x1fffffffu;
        return true;
    }
    std::snprintf(why, why_size, "Xenos CP: GPU address %08x is in no known aperture (RAM's 512 MB, PG, WRITEBACK)", address);
    return false;
}

bool core::ram_read(u32 address, u32 &value, char *why, size_t why_size) const {
    u32 at = 0;
    if (!physical(address, at, why, why_size)) return false;
    const u8 *p = port.ram + at;
    value = gpu_swap(u32{p[0]} | u32{p[1]} << 8 | u32{p[2]} << 16 | u32{p[3]} << 24, address);
    return true;
}

namespace {
// The host's milliseconds since the first call: the traces' times.
double trace_ms() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}
} // namespace

bool core::batch_has_sync() const {
    return std::any_of(commands.begin(), commands.end(), [](const render_command &c) {
        return (c.what == render_command::kind::resolve && !c.keep) || (c.what == render_command::kind::memory_export && !c.keep);
    });
}

bool core::batch_writes_ram() const {
    return !commands.queries.empty() || batch_has_sync();
}

bool core::batch_full() const {
    // A batch ends the pass open at its end: the targets written out, and read back in by the next. Red Dead Redemption's
    // pictures of ~3,700 draws, cut each 256, had ~27 such ends (its scene's target alone 12 MB each way). So where the
    // renderer has work waiting (the last batch not recorded yet, or the GPU two behind) the commands are gathered on, up to
    // XBOX360_BATCH_MOST (1,024, the most a batch holds; 256: as before 2026-12-16).
    static const size_t most = [] {
        const char *e = test_env("XBOX360_BATCH_MOST");
        return e ? std::clamp<size_t>(std::strtoul(e, nullptr, 0), 256, 1024) : size_t{1024};
    }();
    const size_t n = commands.size();
    if (commands.queries.size() >= 4 * most) return true;
    if (n < 256 || (n < most && n % 256)) return false;
    return n >= most || !renderer_behind();
}

bool core::renderer_behind() const {
    if (!renderer.recorded || !renderer.finished || !handed_job) return false;
    return !renderer.recorded(renderer.context, handed_job) || (handed_job > 1 && !renderer.finished(renderer.context, handed_job - 1));
}

// A fence's word after nothing in the batch being recorded but queries' results, while the renderer has work waiting: it need not
// end the batch, which would only wait behind the others. (Saints Row: Gat out of Hell writes ~30 such words a picture among its
// queries: ~36 batches a picture, each with its passes' ends.) XBOX360_HOLD_FENCES=0 (a test's): each ends its batch.
bool core::fence_can_wait() const {
    static const bool off = test_env("XBOX360_HOLD_FENCES") && test_env("XBOX360_HOLD_FENCES")[0] == '0';
    return !off && !batch_resolves && commands.size() < 512 && !batch_has_sync() && renderer_behind();
}

// Whether a query's result still to be written lies over the block at `at`.
bool core::zpd_waits_over(u32 at) const {
    const auto over = [&](const zpd_wait &w) { return w.at < at + 32 && at < w.at + 32; };
    for (u32 line = at / 32; line <= (at + 28) / 32; ++line)
        if (const auto *l = zpd_lines.find(line)) {
            if (over({l->last})) return true;
            // (Blocks at places that are no multiple of 32, beside each other in the line.)
            if (std::any_of(zpd_waiting.begin(), zpd_waiting.end(), over)) return true;
        }
    return false;
}

void core::zpd_waits(u32 at) {
    zpd_waiting.push_back({at, 0});
    for (u32 line = at / 32; line <= (at + 28) / 32; ++line) zpd_lines.add(line, at);
}

void core::zpd_waits_no_more() {
    const u32 at = zpd_waiting.front().at;
    zpd_waiting.pop_front();
    for (u32 line = at / 32; line <= (at + 28) / 32; ++line) zpd_lines.take(line);
}

bool core::flush_batch(u32 why) {
    if (commands.empty()) return true;
    // XBOX360_FLUSH_CENSUS: batches handed over by why, and those ending on a draw (the renderer's pass open at its
    // end, broken there): a line each 3,000.
    static const bool flush_census = test_env("XBOX360_FLUSH_CENSUS") != nullptr;
    if (flush_census) {
        static std::array<u64, 8> count{}, open{};
        static u64 total = 0;
        ++count[why & 7];
        if (commands.size() && commands.back().what == render_command::kind::draw) ++open[why & 7];
        if (++total % 3000 == 0) {
            static const char *names[8] = {"other", "a release of kept resolves", "a settle", "a memory write after the renderer",
                                           "query writes at the ring's end", "resolves or exports held", "an interrupt", "a hand-over"};
            std::fprintf(stderr, "[xenos flush census] last 3000 batches by why (ending on a draw):");
            for (u32 k = 0; k < 8; ++k)
                if (count[k]) std::fprintf(stderr, " %s %llu (%llu)", names[k], (unsigned long long)count[k], (unsigned long long)open[k]);
            std::fprintf(stderr, "\n");
            count.fill(0), open.fill(0);
        }
    }
    u64 f0, f1;
    f0 = emu_rdtsc();
    const bool writes_ram = batch_writes_ram();
    u8 sync_kind = 0;
    for (auto c = commands.rbegin(); c != commands.rend() && !sync_kind; ++c)
        sync_kind = c->what == render_command::kind::resolve && !c->keep ? 1 : c->what == render_command::kind::memory_export && !c->keep ? 2 : 0;
    u8 kind = 0;
    if (writes_ram)
        for (size_t n = commands.size(); !kind; --n) {
            if (!commands.queries.empty() && commands.queries.back().before >= n) kind = 3;
            if (kind || !n) break;
            const render_command &c = commands[n - 1];
            kind = c.what == render_command::kind::resolve && !c.keep ? 1 : c.what == render_command::kind::memory_export && !c.keep ? 2 : 0;
        }
    pending_job = renderer.flush(renderer.context, commands);
    handed_job = std::max(handed_job, pending_job);
    if (writes_ram) ram_job = data_job = pending_job, ram_job_kind = data_job_kind = kind;
    if (sync_kind) sync_job = pending_job, sync_job_kind = sync_kind;
    f1 = emu_rdtsc();
    renderer_ticks.fetch_add(f1 - f0, std::memory_order_relaxed);
    renderer_calls[1].fetch_add(1, std::memory_order_relaxed);
    renderer_call_ticks[1].fetch_add(f1 - f0, std::memory_order_relaxed);
    commands.clear();
    batch_resolves = false;
    if (zpd_unhanded)
        for (auto w = zpd_waiting.rbegin(); w != zpd_waiting.rend() && !w->job; ++w) w->job = pending_job;
    zpd_unhanded = false;
    for (auto w = late_writes.rbegin(); w != late_writes.rend() && !w->job; ++w) w->job = pending_job;
    resolves_held = 0;
    return true;
}

namespace {
struct wait_reason {
    u64 count{}, ticks{};
};
std::mutex wait_reasons_lock;
std::map<std::string, wait_reason> wait_reasons;
// The reason with its hex numbers (4 digits or more) blanked: one line per kind of wait.
std::string reason_kind(const char *reason) {
    std::string out;
    for (const char *p = reason; *p;) {
        size_t n = 0;
        while (std::isxdigit(static_cast<unsigned char>(p[n]))) ++n;
        if (n >= 4 && (p == reason || !std::isalnum(static_cast<unsigned char>(p[-1])))) {
            out += '#';
            p += n;
        } else if (n) {
            out.append(p, n);
            p += n;
        } else out += *p++;
    }
    return out;
}
} // namespace

void core::clear_wait_reasons() {
    const std::lock_guard held(wait_reasons_lock);
    wait_reasons.clear();
}

void core::print_wait_reasons(double seconds) {
    const std::lock_guard held(wait_reasons_lock);
    if (wait_reasons.empty()) return;
    std::vector<std::pair<std::string, wait_reason>> v(wait_reasons.begin(), wait_reasons.end());
    std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second.ticks > b.second.ticks; });
    u64 hz;
    hz = emu_rdtsc_hz();
    for (size_t i = 0; i < v.size() && i < 25; ++i)
        std::fprintf(stderr, "[xbox360 profile]   wait: %.1f a second, %.0f us each: %s\n", v[i].second.count / seconds,
                     1e6 * v[i].second.ticks / hz / v[i].second.count, v[i].first.c_str());
    wait_reasons.clear();
}

void core::hand_kept(u32 begin, u32 end, bool encode) {
    if (encode) {
        render_command c;
        c.what = render_command::kind::encode;
        c.export_begin = begin;
        c.export_bytes = end - begin;
        commands.push_back(std::move(c));
        flush_batch(1);
        // A small surface so asked for: its next resolves converted at once after a few times (taken_back).
        for (const auto &p : pending)
            if (p.kept && p.begin < end && p.end > begin && p.end - p.begin <= 0x40000)
                for (u32 g = p.begin >> 16; g <= (p.end - 1) >> 16 && g < taken_back.size(); ++g)
                    if (taken_back[g] < 255) ++taken_back[g];
    } else if (batch_resolves) {
        flush_batch(1);
    }
}

void core::untrap(u64 lo, u64 hi) {
    if (port.kept_pages) {
        const u64 first = lo >> 12, last = std::min<u64>((hi - 1) >> 12, (port.ram_size - 1) >> 12);
        u64 run = ~0ull;
        for (u64 page = first; page <= last + 1; ++page) {
            bool covered = page > last;
            if (!covered)
                for (const auto &p : pending)
                    if (p.kept && p.begin < ((page + 1) << 12) && p.end > (page << 12)) {
                        covered = true;
                        break;
                    }
            if (!covered && run == ~0ull) run = page;
            if (covered && run != ~0ull) {
                port.kept_pages(port.context, static_cast<u32>(run << 12), static_cast<u32>(std::min<u64>(page << 12, 0xffffffffu)), false);
                run = ~0ull;
            }
        }
    }
}

bool core::leave_to_export(u64 begin, u64 end, std::vector<std::pair<u32, u32>> &over) {
    if (!port.kept_bits) return false;
    struct span {
        u32 region;
        u64 lo, hi;
    };
    std::vector<span> regions;
    for (const auto &p : pending)
        if (p.begin < end && p.end > begin) {
            if (!p.kept || !p.gpu || !p.region) return false;
            if (std::none_of(regions.begin(), regions.end(), [&](const span &s) { return s.region == p.region; })) regions.push_back({p.region, ~0ull, 0});
        }
    if (regions.empty()) return false;
    // (A region that begins before the destination, whole pages of it: its rest stays kept, the renderer's copy cut off where the
    // destination begins. Just Cause 2 exports into the memory one of its targets was resolved into right behind another's, the
    // two one region as they touch: 4.5 MB put into RAM each picture, the GPU waited for. XBOX360_EXPORT_CUT=0: so still.)
    static const bool cut = !(test_env("XBOX360_EXPORT_CUT") && test_env("XBOX360_EXPORT_CUT")[0] == '0');
    for (const auto &p : pending)
        for (auto &s : regions)
            if (p.region == s.region) {
                if (cut && p.end <= begin && !(begin & 0xfff)) continue;
                if (p.begin < begin || p.end > end) return false;
                s.lo = std::min<u64>(s.lo, p.begin), s.hi = std::max<u64>(s.hi, p.end);
            }
    // Pages the CPU took back are RAM's: the copy's bytes there are older.
    for (const auto &s : regions)
        for (u64 page = s.lo >> 12; page <= (s.hi - 1) >> 12; ++page)
            if (!((port.kept_bits[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1)) return false;
    pending.erase_if([&](const pending_surface &p) {
        return p.end > begin && std::any_of(regions.begin(), regions.end(), [&](const span &s) { return s.region == p.region; });
    });
    for (const auto &s : regions) {
        over.emplace_back(static_cast<u32>(s.lo), static_cast<u32>(s.hi));
        untrap(s.lo, s.hi);
    }
    return true;
}

bool core::release_kept(u32 begin, u32 end, char *why, size_t why_size, u32 cause) {
    if (!keep_resolves || end <= begin) return true;
    const bool all = begin == 0 && end == ~0u;
    // Its pages alone, where the GPU has finished them: the rest of their copies stay on the GPU.
    if (!all && cause != RELEASE_WHOLE && port.take_back && port.take_back(port.context, begin, end)) return true;
    // The batch being recorded handed over: its resolves come before the release.
    if (batch_resolves) flush_batch(1);
    // The kept resolves it touches, and every one their copies are joined with (a region).
    std::vector<u32> regions;
    const auto take = [&](u64 b, u64 e) {
        bool grew = false;
        for (const auto &p : pending)
            if (p.kept && (all || (p.begin < e && p.end > b)) && std::find(regions.begin(), regions.end(), p.region) == regions.end())
                regions.push_back(p.region), grew = true;
        return grew;
    };
    take(begin, end);
    u64 lo = begin, hi = end;
    if (!regions.empty()) {
        if (!renderer.release_kept) {
            std::snprintf(why, why_size, "xenos CP: resolves kept on the GPU, and no renderer to put them into RAM");
            return false;
        }
        for (u32 round = 0;; ++round) {
            u64 from = ~0ull, to = 0;
            for (const auto &p : pending)
                if (std::find(regions.begin(), regions.end(), p.region) != regions.end()) from = std::min<u64>(from, p.begin), to = std::max<u64>(to, p.end);
            if (all) from = 0, to = 0xffffffffu;
            u32 out_begin = 0, out_end = 0;
            u64 t0, t1;
            t0 = emu_rdtsc();
            if (!renderer.release_kept(renderer.context, static_cast<u32>(from), static_cast<u32>(std::min<u64>(to, 0xffffffffu)), &out_begin,
                                       &out_end, why, why_size))
                return false;
            t1 = emu_rdtsc();
            renderer_ticks.fetch_add(t1 - t0, std::memory_order_relaxed);
            lo = std::min<u64>(lo, from), hi = std::max<u64>(hi, to);
            if (out_end > out_begin) {
                lo = std::min<u64>(lo, out_begin), hi = std::max<u64>(hi, out_end);
                kept_release_bytes.fetch_add(out_end - out_begin, std::memory_order_relaxed);
            }
            // The renderer's copies reached kept resolves of other regions (joined there): theirs too.
            if (all || round >= 16 || !(out_end > out_begin && take(out_begin, out_end))) break;
        }
        if (!all && (cause == 0 || cause == 2))
            for (const auto &p : pending)
                if (p.end - p.begin <= 0x40000 && std::find(regions.begin(), regions.end(), p.region) != regions.end())
                    for (u32 g = p.begin >> 16; g <= (p.end - 1) >> 16 && g < taken_back.size(); ++g)
                        if (taken_back[g] < 255) ++taken_back[g];
        if (!all)
            for (const auto &p : pending)
                if (p.exporter && p.kept && std::find(regions.begin(), regions.end(), p.region) != regions.end())
                    for (auto &x : exports_sampled)
                        if (x.hash == p.exporter) ++x.released, ++exports_released;
        pending.erase_if([&](const pending_surface &p) { return std::find(regions.begin(), regions.end(), p.region) != regions.end(); });
        kept_releases.fetch_add(1, std::memory_order_relaxed);
        kept_release_causes[std::min<u32>(cause, 5)].fetch_add(1, std::memory_order_relaxed);
    }
    untrap(lo, hi);
    return true;
}

bool core::tidy_pending(render_command &next, char *why, size_t why_size) {
    if (!port.kept_bits || !port.kept_serials) return true;
    const auto kept = [&](u64 page) { return (port.kept_bits[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1; };
    struct span {
        u32 region;
        u64 lo, hi;
        bool live;
    };
    std::vector<span> regions;
    pending.change([&](std::vector<pending_surface> &list) {
        for (auto &p : list) {
            if (!p.kept || p.end <= p.begin) continue;
            bool live = false, own = false;
            for (u64 page = p.begin >> 12; page <= (u64{p.end} - 1) >> 12 && !own; ++page)
                if (kept(page)) live = true, own = port.kept_serials[page].load(std::memory_order_relaxed) <= p.serial;
            if (!own) p.hollow = true, p.picture = false, p.rects_n = 0;
            const auto r = std::find_if(regions.begin(), regions.end(), [&](const span &s) { return s.region == p.region; });
            if (r == regions.end()) regions.push_back({p.region, p.begin, p.end, live});
            else r->lo = std::min<u64>(r->lo, p.begin), r->hi = std::max<u64>(r->hi, p.end), r->live |= live;
        }
    });
    for (const auto &r : regions) {
        // None of its pages kept: its copy let go (nothing to put into RAM), by the renderer as it comes to the next command.
        // (Released as any other until 2026-12-16, every batch up to the copy's last waited for: 10-18 ms a time, ~1,000 times
        // in Rise of the Tomb Raider's climb, half its late pictures.) XBOX360_TIDY_WAIT=1: so still.
        static const bool waits = test_env("XBOX360_TIDY_WAIT") != nullptr;
        if (!r.live && !waits) {
            next.rare_to_set().drop_kept.emplace_back(static_cast<u32>(r.lo), static_cast<u32>(std::min<u64>(r.hi, 0xffffffffu)));
            pending.change([&](std::vector<pending_surface> &list) {
                for (auto &p : list)
                    if (p.region == r.region) p.hollow = true, p.end = p.begin;
            });
            continue;
        }
        if (!r.live) {
            if (!release_kept(static_cast<u32>(r.lo), static_cast<u32>(std::min<u64>(r.hi, 0xffffffffu)), why, why_size, RELEASE_WHOLE)) return false;
            continue;
        }
        pending.change([&](std::vector<pending_surface> &list) {
            pending_surface *first = nullptr;
            for (auto &p : list)
                if (p.hollow && p.region == r.region) {
                    if (!first) first = &p;
                    else first->begin = std::min(first->begin, p.begin), first->end = std::max(first->end, p.end),
                         first->serial = std::max(first->serial, p.serial), p.end = p.begin;
                }
        });
    }
    pending.erase_if([](const pending_surface &p) { return p.hollow && p.end <= p.begin; });
    return true;
}

// XBOX360_RESOLVE_CENSUS=from,to[,every]: each resolve in those frames (every `every`th of them),
// as the resolve trace prints it, its path left alone (a traced resolve is converted on the CPU),
// and each texture their draws read and how (xenos_draw.cpp texture_census_now).
bool census_on(u64 f) {
    static const std::array<u64, 3> census_frames = [] {
        const char *e = test_env("XBOX360_RESOLVE_CENSUS");
        if (!e) return std::array<u64, 3>{~0ull, 0, 1};
        char *end{};
        const u64 from = std::strtoull(e, &end, 0);
        const u64 to = *end == ',' ? std::strtoull(end + 1, &end, 0) : from;
        const u64 every = *end == ',' ? std::max<u64>(1, std::strtoull(end + 1, nullptr, 0)) : 1;
        return std::array<u64, 3>{from, to, every};
    }();
    return f >= census_frames[0] && f <= census_frames[1] && f % census_frames[2] == 0;
}

// LOAD_ALU_CONSTANT from memory exports of the GPU's still to land: where the newest over it wrote all of it, the constants left
// to come (constant_from). Rise of the Tomb Raider works out its ambient light so (harmonics, 128 bytes an object, ~300 objects,
// four exports, each adding to the last's), then loads each object's before its draws: read before they had landed, the ice and
// snow came out cyan, blue and yellow; waited for, ~14 ms of a picture's 45 (2026-12-16).
bool core::load_coming(u32 address, u32 first, u32 words) {
    static const bool off = test_env("XBOX360_EXPORT_READS") && test_env("XBOX360_EXPORT_READS")[0] == '0';
    const u64 b = address & 0x1ffffffcu, e = b + 4ull * words;
    // (While a dump runs they are waited for: it writes each draw's constants as the register file has them, and its replay had
    // drawn with older ones.)
    if (off || dumper || pending.empty() || !pending.any_exported() || !words || first + words > 0x800 || e > port.ram_size || !pending.covers(b, e)) return false;
    const pending_surface *home = nullptr;
    const auto &slim = pending.slims();
    for (size_t n = slim.size(); n-- > 0 && !home;)
        if (b < slim[n].end && e > slim[n].begin) home = &pending[n];
    if (!home || !home->exported || home->begin > b || home->end < e) return false;
    if (renderer.retired_serial && home->serial <= renderer.retired_serial(renderer.context)) return false; // in RAM (land_pending lets it go)
    for (u32 n = 0; n < words; ++n) {
        const u32 w = first + n;
        constants_coming += !constant_from[w];
        constant_from[w] = static_cast<u32>(b) + 4 * n + 1;
        constant_serial[w] = home->serial;
        constant_rows_coming[w >> 8] |= u64{1} << ((w >> 2) & 63);
    }
    return true;
}

void core::constant_written(u32 word) {
    if (!constant_from[word]) return;
    constant_from[word] = 0;
    --constants_coming;
    const u32 row = word & ~3u;
    if (!(constant_from[row] | constant_from[row + 1] | constant_from[row + 2] | constant_from[row + 3])) constant_rows_coming[word >> 8] &= ~(u64{1} << ((word >> 2) & 63));
}

// Those whose exports have landed (up to serial `retired`): RAM's now.
void core::constants_landed(u64 retired) {
    if (!constants_coming) return;
    for (u32 k = 0; k < 8; ++k)
        for (u64 rows = constant_rows_coming[k]; rows; rows &= rows - 1) {
            const u32 row = (k * 64 + static_cast<u32>(std::countr_zero(rows))) * 4;
            for (u32 w = row; w < row + 4; ++w) {
                if (!constant_from[w] || constant_serial[w] > retired) continue;
                u32 v;
                std::memcpy(&v, port.ram + (constant_from[w] - 1), 4);
                file[0x4000 + w] = __builtin_bswap32(v);
                constant_written(w);
            }
        }
}

void core::note_constant_reads(render_command &c) const {
    const auto from = [&](u32 base, u32 rows) {
        for (u32 k = base / 256; k < (base + 4 * rows + 255) / 256; ++k)
            for (u64 some = constant_rows_coming[k]; some; some &= some - 1) {
                const u32 row = (k * 64 + static_cast<u32>(std::countr_zero(some))) * 4;
                if (row >= base + 4 * rows) return;
                for (u32 w = row; w < row + 4; ++w) {
                    if (!constant_from[w]) continue;
                    if (!c.rare().constant_reads.empty())
                        if (auto &last = c.rare_to_set().constant_reads.back(); last.to + last.words == w && last.address + 4 * last.words == constant_from[w] - 1 && last.serial == constant_serial[w]) {
                            ++last.words;
                            continue;
                        }
                    c.rare_to_set().constant_reads.push_back({w, 1, constant_from[w] - 1, constant_serial[w]});
                }
            }
    };
    if (c.vs) from(0, c.vs->constants);
    if (c.ps) from(0x400, c.ps->constants);
}

// Constants the CPU is to work with itself (a memory export it makes, or tries): any still to come waited for.
bool core::constants_here(const shader *vs, const char *reason, char *why, size_t why_size) {
    if (!constants_coming || !vs) return true;
    render_command c;
    c.vs = std::shared_ptr<const shader>(std::shared_ptr<const shader>(), vs);
    note_constant_reads(c);
    return c.rare().constant_reads.empty() || settle_pending(reason, why, why_size);
}

bool core::land_pending(u32 address, u32 bytes, const char *reason, char *why, size_t why_size) {
    if (pending.empty() || !bytes) return true;
    const u64 b = address & 0x1ffffffcu, e = b + bytes;
    if (!pending.covers(b, e)) return true; // nothing pending there
    // (Nor where all that reaches in is kept and its pages there are RAM's again: each draw's constants, in Red Dead Redemption.)
    if ((!pending.any_unkept() || b >= pending.unkept_to() || e <= pending.unkept_from()) && !any_page_kept(b, e)) return true;
    const auto over = [&](const pending_list::slim &p) { return b < p.end && e > p.begin; };
    // The entries reaching in: the list's answer for the range (all of them where it lists only some).
    const auto reaching = [&](auto &&each) {
        const auto &slim = pending.slims();
        const pending_list::answer here = pending.about(static_cast<u32>(b), bytes);
        const size_t n = here.over_more ? slim.size() : here.over_n;
        for (size_t k = 0; k < n; ++k)
            if (const size_t i = here.over_more ? k : here.over[k]; over(slim[i]) && !each(i, slim[i])) return;
    };
    bool unkept_over = false;
    reaching([&](size_t, const pending_list::slim &p) {
        unkept_over |= !p.kept;
        return !unkept_over;
    });
    if (renderer.retired_serial && unkept_over) {
        const u64 retired = renderer.retired_serial(renderer.context);
        pending.erase_if([&](const pending_surface &p) { return p.serial && p.serial <= retired && !p.kept; });
        retired_seen = std::max(retired_seen, retired);
        constants_landed(retired);
    }
    bool wait = false, kept = false;
    reaching([&](size_t i, const pending_list::slim &p) { // (as the list is now, the retired gone)
        if (p.kept) {
            kept |= any_page_kept(std::max<u64>(b, p.begin), std::min<u64>(e, p.end));
            return true;
        }
        wait = true;
        if (const u64 exporter = pending[i].exporter;
            p.exported && std::find(exports_read_here.begin(), exports_read_here.end(), exporter) == exports_read_here.end())
            exports_read_here.push_back(exporter);
        return true;
    });
    if (kept && !release_kept(static_cast<u32>(b) & ~0xfffu, static_cast<u32>(std::min<u64>((e + 0xfff) & ~u64{0xfff}, 0xffffffffu)), why, why_size, 4)) return false;
    return !wait || settle_pending(reason, why, why_size);
}

bool core::settle_pending(const char *reason, char *why, size_t why_size) {
    if (!jobs_unsettled) return true;
    deferred_writes.clear();
    deferred_overflow = false;
    // The resolves and query writes still being recorded go first.
    if (batch_resolves || zpd_unhanded) flush_batch(2);
    if (draw_trace && tracing.load(std::memory_order_relaxed)) std::fprintf(stderr, "[xenos cp] waits for the renderer: %s\n", reason);
    jobs_unsettled = renderer_writes_later = false;
    // (Resolves kept on the GPU stay pending: their bytes go into RAM only when something else
    // reaches them, release_kept.)
    pending.erase_if([](const pending_surface &p) { return !p.kept; });
    u64 t0, t1;
    t0 = emu_rdtsc();
    const bool ok = renderer.settle(renderer.context, pending_job, port.ram, port.ram_size, why, why_size);
    t1 = emu_rdtsc();
    renderer_ticks.fetch_add(t1 - t0, std::memory_order_relaxed);
    renderer_calls[0].fetch_add(1, std::memory_order_relaxed);
    renderer_call_ticks[0].fetch_add(t1 - t0, std::memory_order_relaxed);
    static const bool count_reasons = test_env("XBOX360_WAIT_REASONS") != nullptr;
    if (count_reasons) {
        const std::lock_guard held(wait_reasons_lock);
        wait_reason &r = wait_reasons[reason_kind(reason)];
        ++r.count;
        r.ticks += t1 - t0;
    }
    // Everything handed over is done: the writes and interrupts that waited for it made and raised.
    constants_landed(~0ull);
    if (ok) apply_late_writes(true);
    return ok && (late_interrupts.empty() || raise_late(why, why_size));
}

// Real time (XBOX360_PROMPT_INTERRUPTS=0 turns it off): Direct3D's interrupt handshake not held for
// the host's GPU (Xenia's way). The scratch registers' writebacks land in RAM at once and an INTERRUPT is
// raised as the CP reaches it, not once the renderer has done the work before it: what that work
// read the CP captured as it recorded it, so only its writes into RAM (resolves, fences) come later,
// and the fences (EVENT_WRITE, MEM_WRITE) still wait for it.
bool core::prompt_interrupts() const {
    static const bool prompt = [] {
        const char *v = test_env("XBOX360_PROMPT_INTERRUPTS");
        return !v || v[0] != '0';
    }();
    return prompt && async_resolves.load(std::memory_order_relaxed);
}

bool core::ram_write(u32 address, u32 value, char *why, size_t why_size, bool now) {
    u32 at = 0;
    if (!physical(address, at, why, why_size)) return false;
    if (keep_resolves && any_page_kept(at, u64{at} + 4))
        for (const auto &p : pending)
            if (p.kept && at < p.end && at + 4 > p.begin) {
                if (!release_kept(at & ~0xfffu, (at & ~0xfffu) + 0x1000, why, why_size, 4)) return false;
                break;
            }
    // A write the CPU can see comes after the resolves before it, as the GPU's fences do: in real
    // time handed to the renderer to make once they are done, else made once they are.
    // XBOX360_RPTR_LATE=1 (a bisecting aid): the read pointer's writeback too, as fences are (else at
    // once: the CP's progress, not the GPU's work).
    static const bool rptr_late = test_env("XBOX360_RPTR_LATE") != nullptr;
    if ((address != rb_rptr_addr || rptr_late) && jobs_unsettled && !now) {
        // XBOX360_FENCES_AFTER_ALL=1: after every job handed over (as before 2026-12-14), else only after the
        // jobs that write RAM themselves (data_job): what a CPU can see of the GPU's work before it. Draws
        // into EDRAM it cannot see, and their inputs were copied as they were recorded. Far Cry 3 writes
        // ~2,100 such words a second and calls back after them ~170 times; each waited for every draw
        // before it, 3.5 ms.
        static const bool after_all = test_env("XBOX360_FENCES_AFTER_ALL") && test_env("XBOX360_FENCES_AFTER_ALL")[0] == '1';
        if (!after_all && async_resolves.load(std::memory_order_relaxed) && renderer.finished) {
            const u32 word = gpu_swap(value, address);
            if (batch_resolves || zpd_unhanded || batch_writes_ram()) {
                if (fence_can_wait()) {
                    late_writes.push_back({0, at, word}); // (its job's number once the batch goes: flush_batch)
                    if (deferred_writes.size() < DEFERRED_LIMIT || deferred_writes.contains(at & ~3u)) deferred_writes[at & ~3u] = word;
                    else deferred_overflow = true;
                    return true;
                }
                flush_batch(3);
            }
            if (late_writes.empty() && (!data_job || renderer.finished(renderer.context, data_job))) {
                // None pending: made now (below).
            } else {
                if (draw_trace && tracing.load(std::memory_order_relaxed))
                    std::fprintf(stderr, "[xenos cp] memory write %08x = %08x (after the GPU's writes into RAM)\n", address, value);
                late_writes.push_back({data_job, at, word});
                ram_job = std::max(ram_job, data_job), ram_job_kind = data_job_kind;
                if (deferred_writes.size() < DEFERRED_LIMIT || deferred_writes.contains(at & ~3u)) deferred_writes[at & ~3u] = word;
                else deferred_overflow = true;
                return true;
            }
        } else if (async_resolves.load(std::memory_order_relaxed) && renderer.write_later) {
            if (draw_trace && tracing.load(std::memory_order_relaxed))
                std::fprintf(stderr, "[xenos cp] memory write %08x = %08x (after the renderer)\n", address, value);
            // After the batch being recorded, whose resolves and query writes come before it.
            if (batch_resolves || zpd_unhanded) flush_batch(3);
            u64 w0, w1;
            w0 = emu_rdtsc();
            pending_job = renderer.write_later(renderer.context, at, gpu_swap(value, address));
            renderer_writes_later = true;
            handed_job = std::max(handed_job, pending_job);
            ram_job = sync_job = pending_job, ram_job_kind = sync_job_kind = 4;
            if (deferred_writes.size() < DEFERRED_LIMIT || deferred_writes.contains(at & ~3u)) deferred_writes[at & ~3u] = gpu_swap(value, address);
            else deferred_overflow = true; // too many to list: any poll waits
            w1 = emu_rdtsc();
            renderer_ticks.fetch_add(w1 - w0, std::memory_order_relaxed);
            renderer_calls[2].fetch_add(1, std::memory_order_relaxed);
            renderer_call_ticks[2].fetch_add(w1 - w0, std::memory_order_relaxed);
            return true;
        } else if (!settle_pending("a CPU-visible write", why, why_size)) return false;
    }
    // XBOX360_RESOLVE_TRACE=2: the CPU-visible writes packets make (not the read pointer's).
    if (draw_trace && address != rb_rptr_addr && tracing.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[xenos cp] memory write %08x = %08x\n", address, value);
    const u32 v = gpu_swap(value, address);
    u8 *p = port.ram + at;
    for (u32 i = 0; i < 4; ++i) p[i] = static_cast<u8>(v >> (8 * i));
    written_counts[address == rb_rptr_addr ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
    if (port.memory_written && !quiet_writes) port.memory_written(port.context);
    return true;
}

void core::write_back_rptr() {
    if ((rb_cntl & REG::CNTL_NO_UPDATE) || !rb_rptr_addr) return;
    char why[160];
    if (!ram_write(rb_rptr_addr, rptr, why, sizeof why)) {
        report_unmodelled("xenos CP", "the read pointer's writeback address is outside RAM: not written", rb_rptr_addr);
        return;
    }
    report_unmodelled("xenos CP", "read pointer written back where the CP stops (RB_BLKSZ's cadence not modelled)");
}

bool core::write_register(u32 index, u32 value, char *why, size_t why_size) {
    if (index >= REG::REGISTER_COUNT) {
        std::snprintf(why, why_size, "Xenos CP: a packet writes register %04x (%08x), past the register file", index, value);
        return false;
    }
    // The context and the constants (most of a ring's writes): kept, once each has been reported (below).
    static const bool watched = test_env("XBOX360_REG_WATCH") != nullptr;
    if (index >= render_command::CONTEXT_BASE && !watched && written_reported[index]) {
        file[index] = value;
        if (constants_coming && index - 0x4000u < 0x800u) constant_written(index - 0x4000u); // (as below)
        return true;
    }
    // XBOX360_REG_WATCH=first,last[,from frame] (hex register indices): each write into that range, with
    // the frame and the packet writing it (its opcode; 0x100 a type-0 register write), the first 4,000.
    static u32 watch_first = 1, watch_last = 0;
    static unsigned long long watch_from = 0;
    static long watch_left = [] {
        const char *e = test_env("XBOX360_REG_WATCH");
        if (!e) return 0L;
        if (std::sscanf(e, "%x,%x,%llu", &watch_first, &watch_last, &watch_from) < 2) watch_last = watch_first;
        return 4000L;
    }();
    if (watch_left > 0 && index >= watch_first && index <= watch_last && frame.load(std::memory_order_relaxed) >= watch_from) {
        --watch_left;
        std::fprintf(stderr, "[xenos reg watch] frame %llu: %04x = %08x (%g) by packet %02x\n",
                     static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), index, value, std::bit_cast<float>(value), watching_opcode);
    }
    if (port.board_register) {
        // XBOX360_DISPLAY_TRACE=1: a display register written from the ring (a swap's flip, the
        // display's lookup table), with what the CP held.
        static const bool display_trace = test_env("XBOX360_DISPLAY_TRACE") != nullptr;
        if (display_trace && index >= REG::DISPLAY_FIRST && index < REG::DISPLAY_END)
            std::fprintf(stderr, "[xenos cp] display register +0x%04x = %08x from the ring (frame %llu), %zu commands held, %u resolves\n",
                         index * 4, value, static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), commands.size(),
                         resolves_held);
        bool handled = false;
        if (!port.board_register(port.context, index, true, value, handled, why, why_size)) return false;
        if (handled) return true;
    }
    static const bool packet_trace = test_env("XBOX360_RESOLVE_TRACE") && test_env("XBOX360_RESOLVE_TRACE")[0] == '3';
    if (packet_trace && tracing.load(std::memory_order_relaxed) && ((index >= REG::SCRATCH_REG0 && index <= REG::SCRATCH_REG7) || index == 0x5c8))
        std::fprintf(stderr, "[xenos cp] %.3f ms register %04x = %08x\n", trace_ms(), index, value);
    if (index >= REG::SCRATCH_REG0 && index <= REG::SCRATCH_REG7) {
        file[index] = value;
        const u32 n = index - REG::SCRATCH_REG0;
        // Written back where SCRATCH_UMSK has its bit (Xenia: big-endian, whatever SCRATCH_ADDR's low bits).
        if (scratch_umsk & (1u << n)) return ram_write(((scratch_addr & ~3u) + 4 * n) | 2, value, why, why_size, prompt_interrupts());
        return true;
    }
    switch (index) {
        case REG::CP_CPU_INT_ACK:
            // Direct3D's stream acknowledges its own INTERRUPT right after it, the XPS line
            // already raised.
            cpu_int_status &= ~value;
            note_int('A', value);
            return true;
        case REG::COHER_STATUS_HOST:
            // A coherency request (Direct3D waits on bit 31 after it). No GPU caches are modelled:
            // done at once.
            file[index] = value & 0x7fffffffu;
            report_unmodelled("xenos CP", "a coherency request (COHER_STATUS_HOST): done at once, no GPU caches modelled", value);
            return true;
        case REG::SCRATCH_UMSK:
        case REG::SCRATCH_ADDR:
            // Direct3D sets the scratch writeback through the ring (1888's bootanim).
            (index == REG::SCRATCH_UMSK ? scratch_umsk : scratch_addr) = value;
            return true;
        case REG::CP_RB_BASE: case REG::CP_RB_CNTL: case REG::CP_RB_RPTR_ADDR: case REG::CP_RB_RPTR:
        case REG::CP_RB_WPTR: case REG::CP_RB_WPTR_DELAY: case REG::CP_RB_RPTR_WR: case REG::CP_ME_CNTL:
            std::snprintf(why, why_size, "Xenos CP: a packet writes the CP's own register %04x (%08x)", index, value);
            return false;
    }
    file[index] = value;
    if (constants_coming && index - 0x4000u < 0x800u) constant_written(index - 0x4000u);
    if (!written_reported[index]) {
        written_reported[index] = true;
        report_unmodelled("xenos CP", "a register written by a packet: kept in the register file (by index)", index);
    }
    return true;
}

bool core::read_register(u32 index, u32 &value, char *why, size_t why_size) {
    if (index >= REG::REGISTER_COUNT) {
        std::snprintf(why, why_size, "Xenos CP: a packet reads register %04x, past the register file", index);
        return false;
    }
    if (port.board_register) {
        bool handled = false;
        if (!port.board_register(port.context, index, false, value, handled, why, why_size)) return false;
        if (handled) return true;
    }
    bool handled = false;
    if (!mmio(index, false, value, handled, why, why_size)) return false;
    if (!handled) value = file[index];
    return true;
}

void core::take_posted() {
    if (!posted.exchange(false, std::memory_order_acq_rel)) return;
    wptr = posted_wptr.load(std::memory_order_relaxed) % ring_dwords();
    // As a CP_RB_WPTR store below: nothing runs while the pointers are being reset.
    if (rb_cntl & REG::CNTL_RPTR_WR_ENA) return;
    waiting = false;
    run_owed = true;
}

bool core::lock_free(u32 index, bool writing, u32 &value) {
    if (writing) {
        if (index != REG::CP_CPU_INT_ACK) return false;
        cpu_int_status.fetch_and(~value, std::memory_order_acq_rel);
        note_int('A', value);
        return true;
    }
    if (index == REG::CP_CPU_INT_STATUS) {
        value = cpu_int_status.load(std::memory_order_acquire);
        note_int('S', value);
        return true;
    }
    // The graphics interrupt handler's first read, at every vertical blank (mmio has the rest on it). Under the GPU's lock
    // it waited, interrupts held off, for as long as the GPU's thread waited for the renderer: 25.6 s of Rise of the Tomb
    // Raider's first 190, up to 143 ms at a time, a third of the climb's vertical blanks late or seen as one with the next.
    if (index == REG::MASTER_INT_SIGNAL) {
        value = 0;
        report_unmodelled("xenos CP", "MASTER_INT_SIGNAL read: 0, no block's graphics interrupt modelled");
        return true;
    }
    if (index >= REG::SCRATCH_REG0 && index <= REG::SCRATCH_REG7) {
        value = std::atomic_ref<u32>(file[index]).load(std::memory_order_relaxed);
        return true;
    }
    return false;
}

bool core::run_posted(char *why, size_t why_size) {
    take_posted();
    if (!run_owed) return true;
    // The renderer far behind (BACKLOG_JOBS handed and not yet recorded: its queue near full): the
    // ring left for a later turn, as the chip's CP stalls behind a busy GPU while the rest goes on.
    // The device thread had waited at a hand-over instead, and its timeline with it: the machine's
    // clock, audio and interrupts stood still until the worker caught up (Dishonored's "Sim speed
    // 0%" stalls while walking, Tomb Raider's storm: 17 ms of machine time in 74 ms of wall).
    if (renderer.recorded && handed_job > BACKLOG_JOBS && !renderer.recorded(renderer.context, handed_job - BACKLOG_JOBS)) {
        backlog_holds.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    run_owed = false;
    return run(why, why_size);
}

bool core::mmio(u32 index, bool writing, u32 &value, bool &handled, char *why, size_t why_size) {
    handled = true;
    // A CP_RB_WPTR posted before this access is in first (post_wptr).
    if (posted.load(std::memory_order_acquire)) take_posted();
    if (index >= REG::SCRATCH_REG0 && index <= REG::SCRATCH_REG7) {
        if (writing) return write_register(index, value, why, why_size);
        value = file[index];
        return true;
    }
    u32 *reg = nullptr;
    switch (index) {
        case REG::MASTER_INT_SIGNAL:
            if (writing) {
                std::snprintf(why, why_size, "Xenos: MASTER_INT_SIGNAL written (%08x): it is read only", value);
                return false;
            }
            // The graphics interrupt's sources. The CP's interrupts to the CPUs go through the
            // XPS lines, not this one; no other block's (the display's, RBBM's) are modelled.
            value = 0;
            report_unmodelled("xenos CP", "MASTER_INT_SIGNAL read: 0, no block's graphics interrupt modelled");
            return true;
        case REG::CP_CPU_INT_STATUS:
            if (writing) {
                std::snprintf(why, why_size, "Xenos CP: CP_CPU_INT_STATUS written (%08x): it is read only", value);
                return false;
            }
            value = cpu_int_status;
            note_int('S', value);
            return true;
        case REG::CP_CPU_INT_ACK:
            // Bits written 1 clear those in CP_CPU_INT_STATUS: the CP's interrupt registers come in
            // the Adreno 2xx's (the Xenos's line) triple of control, status and acknowledge, and
            // Linux's msm a2xx_gpu.c acknowledges its CP_INT_STATUS by writing what it read to
            // CP_INT_ACK, RBBM_INT_ACK the same.
            // CB_B 1942 writes all ones and reads it back (its table at 0x6930), throwing the value
            // away: a read gives 0, reported, as nothing says what it gives.
            if (!writing) {
                report_unmodelled("xenos CP", "CP_CPU_INT_ACK read: 0 (what it reads has no source)");
                value = 0;
                return true;
            }
            cpu_int_status &= ~value;
            note_int('A', value);
            return true;
        case REG::CP_CPU_INT_CNTL: reg = &cpu_int_cntl; break;
        case REG::CP_RB_BASE:
            // A trace, not a report: each ring set up (the kernel's, then each Direct3D device's).
            if (writing) std::fprintf(stderr, "[xenos] CP_RB_BASE %08x\n", value);
            reg = &rb_base;
            break;
        case REG::CP_RB_RPTR_ADDR: reg = &rb_rptr_addr; break;
        case REG::CP_RB_WPTR_DELAY: reg = &rb_wptr_delay; break;
        case REG::SCRATCH_UMSK: reg = &scratch_umsk; break;
        case REG::SCRATCH_ADDR: reg = &scratch_addr; break;
        case REG::CP_RB_CNTL:
            if (!writing) {
                value = rb_cntl;
                return true;
            }
            rb_cntl = value;
            return true;
        case REG::CP_RB_RPTR:
            if (writing) {
                std::snprintf(why, why_size, "Xenos CP: CP_RB_RPTR written (%08x): it is read only (CP_RB_RPTR_WR sets it)", value);
                return false;
            }
            value = rptr;
            return true;
        case REG::CP_RB_RPTR_WR:
            // CB_B 1942 clears it with the write enable off and reads it back (its table at 0x6930):
            // kept and read back as written (inferred), the read pointer moved only when enabled.
            if (!writing) {
                report_unmodelled("xenos CP", "CP_RB_RPTR_WR read: what was last written (inferred; no source)");
                value = rb_rptr_wr;
                return true;
            }
            rb_rptr_wr = value;
            if (!(rb_cntl & REG::CNTL_RPTR_WR_ENA)) {
                report_unmodelled("xenos CP", "CP_RB_RPTR_WR written without CP_RB_CNTL's write enable (bit 31): kept, "
                                              "the read pointer left as it is", value);
                return true;
            }
            rptr = value % ring_dwords();
            waiting = false;
            return true;
        case REG::CP_RB_WPTR:
            if (!writing) {
                value = wptr;
                return true;
            }
            wptr = value % ring_dwords();
            // While CP_RB_CNTL's write enable is set the pointers are being reset (libxenon's
            // Xe_pSetupRingbuffer): nothing runs.
            if (rb_cntl & REG::CNTL_RPTR_WR_ENA) return true;
            waiting = false;
            return run(why, why_size);
        case REG::CP_ME_CNTL:
            if (!writing) {
                value = me_cntl;
                return true;
            }
            me_cntl = value;
            if (!halted() && rptr != wptr && !waiting) return run(why, why_size);
            return true;
        default:
            handled = false;
            return true;
    }
    if (writing) *reg = value;
    else value = *reg;
    return true;
}

namespace {
// XBOX360_HOLD_LOG=n[,skip]: n held WAIT_REG_MEMs (after the first skip), how long each held and
// when the interrupt before it was raised.
long hold_log = -1, hold_skip = 0;
std::chrono::steady_clock::time_point hold_since{}, interrupt_raised{};
u32 hold_poll = 0;
bool holding = false;
} // namespace

namespace {
std::array<std::atomic<u64>, 5> interrupt_waits{}, interrupt_wait_ticks{};
u64 counter_now() {
    u64 t;
    t = emu_rdtsc();
    return t;
}
} // namespace

void core::print_interrupt_waits(double seconds) {
    u64 hz;
    hz = emu_rdtsc_hz();
    static const char *const KIND[5] = {"nothing (raised at once)", "a resolve into RAM", "a memory export", "a query's write", "a write after the renderer"};
    for (u32 k = 0; k < 5; ++k) {
        const u64 n = interrupt_waits[k].exchange(0), t = interrupt_wait_ticks[k].exchange(0);
        if (n && seconds > 0) std::fprintf(stderr, "[xbox360 profile]   INTERRUPTs waiting for %s: %.1f a second, %.2f ms each\n", KIND[k], n / seconds, 1e3 * t / hz / n);
    }
}

void core::apply_late_writes(bool all) {
    bool any = false;
    while (!late_writes.empty() && (all || (late_writes.front().job && (!renderer.finished || renderer.finished(renderer.context, late_writes.front().job))))) {
        const late_write &w = late_writes.front();
        u8 *p = port.ram + w.at;
        for (u32 i = 0; i < 4; ++i) p[i] = static_cast<u8>(w.word >> (8 * i));
        late_writes.pop_front();
        any = true;
    }
    // All of them in RAM: no word is still to come (deferred_writes), and a memory poll reads RAM. Left there, an old word
    // answered for one the CP or the CPU had written since: a WAIT_REG_MEM passed on it ran the ring ahead of the game
    // (Batman: Arkham City hung after its logos, every time), and one it did not pass waited for the whole renderer.
    if (any && late_writes.empty() && !renderer_writes_later) deferred_writes.clear(), deferred_overflow = false;
    if (any) written_counts[2].fetch_add(1, std::memory_order_relaxed);
    if (any && port.memory_written) port.memory_written(port.context);
}

bool core::raise_late(char *why, size_t why_size) {
    // The writes before them first (an INTERRUPT's callback sees them).
    if (!late_writes.empty()) apply_late_writes(false);
    while (!late_interrupts.empty() &&
           (!renderer.finished || renderer.finished(renderer.context, late_interrupts.front().job) ||
            (late_interrupts.front().deadline != ~0ull && port.gpu_clocks && port.gpu_clocks(port.context) >= late_interrupts.front().deadline))) {
        interrupt_raised = std::chrono::steady_clock::now();
        const u32 mask = late_interrupts.front().mask;
        // XBOX360_STORE_CHECK: the INTERRUPTs raised at their hold's end, the work before them not done.
        static const bool store_check = test_env("XBOX360_STORE_CHECK") != nullptr;
        if (store_check && renderer.finished) {
            static u64 raised = 0, early = 0;
            early += !renderer.finished(renderer.context, late_interrupts.front().job);
            if (++raised % 1000 == 0)
                std::fprintf(stderr, "[xenos store check] frame %llu: INTERRUPTs raised %llu, %llu of them before the renderer had finished the work they wait for\n",
                             static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), static_cast<unsigned long long>(raised),
                             static_cast<unsigned long long>(early));
        }
        {
            const auto &li = late_interrupts.front();
            const u32 k = std::min<u32>(li.kind, 4);
            interrupt_waits[k].fetch_add(1, std::memory_order_relaxed);
            if (li.pushed) interrupt_wait_ticks[k].fetch_add(counter_now() - li.pushed, std::memory_order_relaxed);
        }
        late_interrupts.pop_front();
        cpu_int_status.fetch_or(mask, std::memory_order_acq_rel);
        note_int('R', mask);
        if (!port.interrupt || !port.interrupt(port.context, mask, why, why_size)) return false;
    }
    return true;
}

bool core::retry(char *why, size_t why_size) {
    if ((!late_interrupts.empty() || !late_writes.empty()) && !raise_late(why, why_size)) return false;
    if (!waiting) return true;
    waiting = false;
    return run(why, why_size);
}

u32 core::left(const stream &s) const {
    return s.ring ? (s.end + s.size - s.at) % s.size : s.end - s.at;
}

bool core::read_slow(stream &s, u32 &word, char *why, size_t why_size) {
    if (s.at == s.end) {
        std::snprintf(why, why_size, "Xenos CP: a packet runs past the %s's end", s.ring ? "ring's write pointer" : "indirect buffer");
        return false;
    }
    if (const u32 at = s.base + 4 * s.at; !(at & 3) && port.ram && u64{at} + 4 <= port.ram_size) std::memcpy(&word, port.ram + at, 4);
    else if (!ram_read(at, word, why, why_size)) return false;
    word = gpu_swap(word, s.swap); // ram_read left it as stored; the stream's swap applies
    s.at = s.ring ? (s.at + 1) % s.size : s.at + 1;
    return true;
}

// The next `count` words of a stream as they lie in RAM, where they do in one piece; nullptr where not.
const u8 *core::in_place(const stream &s, u32 count) const {
    const u32 at = s.base + 4 * s.at;
    if ((s.ring && s.at + count > s.size) || left(s) < count || (at & 3) || !port.ram || u64{at} + 4ull * count > port.ram_size) return nullptr;
    return port.ram + at;
}

// Registers from `index` on written with the next `count` words (constants, hundreds at a time).
bool core::write_registers(stream &s, u32 index, u32 count, char *why, size_t why_size) {
    static const bool watched = test_env("XBOX360_REG_WATCH") != nullptr;
    const u8 *from = index >= render_command::CONTEXT_BASE && u64{index} + count <= REG::REGISTER_COUNT && !watched ? in_place(s, count) : nullptr;
    if (from && written_run[index] < count) {
        for (u32 n = 0; n < count && from; ++n)
            if (!written_reported[index + n]) from = nullptr;
        if (from) written_run[index] = static_cast<u16>(count);
    }
    if (!from) {
        for (u32 n = 0; n < count; ++n) {
            u32 v = 0;
            if (!read(s, v, why, why_size) || !write_register(index + n, v, why, why_size)) return false;
        }
        return true;
    }
    u32 *const to = file.data() + index;
    const auto take = [&]<u32 SWAP>() {
        for (u32 n = 0; n < count; ++n) {
            u32 v;
            std::memcpy(&v, from + 4 * n, 4);
            to[n] = gpu_swap(v, SWAP);
        }
    };
    if ((s.swap & 3) == 2) take.template operator()<2>();
    else if ((s.swap & 3) == 1) take.template operator()<1>();
    else if ((s.swap & 3) == 3) take.template operator()<3>();
    else take.template operator()<0>();
    // As write_register: a constant written here is no longer one still coming from memory.
    if (constants_coming)
        for (u32 n = 0; n < count; ++n)
            if (index + n - 0x4000u < 0x800u) constant_written(index + n - 0x4000u);
    s.at = s.ring ? (s.at + count) % s.size : s.at + count;
    return true;
}

bool core::run(char *why, size_t why_size) {
    // For the frontend's and the slow pictures' lines: its time, what it waits for the renderer in it counted in renderer_ticks.
    struct run_timer {
        std::atomic<u64> &total;
        u64 from;
        static u64 now() {
            u64 t;
            t = emu_rdtsc();
            return t;
        }
        ~run_timer() { total.fetch_add(now() - from, std::memory_order_relaxed); }
    } timed{run_ticks, run_timer::now()};
    // A session of the RAM write log, opened by the run's first texture (texture_index::session,
    // capture): the pages written since the last folded in then, those its textures were read from
    // armed at the run's end. A run that reads no texture (a held ring's poll) opens none. Without
    // the log, textures hashed in the last run may have been written since: hashed again.
    struct log_session {
        texture_index &t;
        ~log_session() {
            if (t.session_open) jsm::g_ram_write_log.end_session();
            t.session_open = false;
        }
    } session{textures};
    textures.blocks = renderer.keeps_blocks;
    textures.pictures_shown(flips.load(std::memory_order_acquire), front_resolves.load(std::memory_order_acquire));

    if (!jsm::g_ram_write_log.active()) textures.forget_reads();
    if ((!late_interrupts.empty() || !late_writes.empty()) && !raise_late(why, why_size)) return false;
    if (halted()) {
        report_unmodelled("xenos CP", "the ring written while the micro-engine is halted (CP_ME_CNTL bit 28): held");
        return true;
    }
    if (!rb_base) {
        std::snprintf(why, why_size, "Xenos CP: the ring run with no CP_RB_BASE");
        return false;
    }
    if (ib_held) {
        bool held = false;
        stream s = held_ib;
        ib_held = false;
        if (!run_indirect(s, held, why, why_size)) return false;
        if (held) {
            waiting = true;
            return true;
        }
    }
    stream s{rb_base, ring_dwords(), rptr, wptr, (rb_cntl >> 16) & 3, true, words_of(rb_base, ring_dwords())};
    while (s.at != s.end) {
        const u32 start = s.at;
        bool held = false;
        if (!packet(s, held, why, why_size)) {
            rptr = start;
            return false;
        }
        if (held) {
            waiting = true;
            // Held in an indirect buffer: the ring goes on past the packet that called it, and
            // the buffer resumes first. Held in the ring: the wait is read again.
            if (ib_held) rptr = s.at;
            break;
        }
        rptr = s.at;
    }
    // Query writes go to the renderer now, not with the next full batch: the CPU may be waiting
    // for them with nothing more on the ring.
    if (zpd_unhanded) flush_batch(4);
    write_back_rptr();
    return true;
}

bool core::indirect(u32 address, u32 dwords, bool &held, char *why, size_t why_size) {
    if (address & 3)
        report_unmodelled("xenos CP", "an indirect buffer's address with low bits set (an endian mode?): its words swapped as the ring's", address & 3);
    stream s{address & ~3u, 0, 0, dwords, (rb_cntl >> 16) & 3, false, words_of(address & ~3u, dwords)};
    return run_indirect(s, held, why, why_size);
}

bool core::run_indirect(stream &s, bool &held, char *why, size_t why_size) {
    while (s.at != s.end) {
        const u32 start = s.at;
        if (!packet(s, held, why, why_size)) {
            return false;
        }
        if (held) {
            if (ib_held) {
                // Held in a buffer inside this one: this one's rest would be lost.
                    std::snprintf(why, why_size, "Xenos CP: a WAIT_REG_MEM waits in an indirect buffer two deep (%08x): resuming there is not modelled", s.base);
                return false;
            }
            s.at = start;
            held_ib = s;
            ib_held = true;
            report_unmodelled("xenos CP", "a WAIT_REG_MEM holds an indirect buffer (resumed before the ring)");
            break;
        }
    }
    return true;
}

bool core::packet(stream &s, bool &held, char *why, size_t why_size) {
    u32 header = 0;
    if (!read(s, header, why, why_size)) return false;
    // A zero word: Xenia skips it as one word; Direct3D pads with them.
    if (header == 0) return true;
    watching_opcode = 0x100; // (a type-3 packet's own opcode below)
    switch (header >> 30) {
        case 0: {
            const u32 count = ((header >> 16) & 0x3fff) + 1, base = header & 0x7fff;
            const bool one = header & 0x8000;
            if (left(s) < count) {
                std::snprintf(why, why_size, "Xenos CP: a type-0 packet (%08x) of %u words with %u left", header, count, left(s));
                return false;
            }
            if (!one) return write_registers(s, base, count, why, why_size);
            for (u32 n = 0; n < count; ++n) {
                u32 v = 0;
                if (!read(s, v, why, why_size) || !write_register(base, v, why, why_size)) return false;
            }
            return true;
        }
        case 1: {
            u32 a = 0, b = 0;
            return read(s, a, why, why_size) && read(s, b, why, why_size) && write_register(header & 0x7ff, a, why, why_size) &&
                   write_register((header >> 11) & 0x7ff, b, why, why_size);
        }
        case 2: return true;
        default: return type3(s, header, held, why, why_size);
    }
}

bool core::type3(stream &s, u32 header, bool &held, char *why, size_t why_size) {
    const u32 opcode = (header >> 8) & 0x7f, count = ((header >> 16) & 0x3fff) + 1;
    watching_opcode = opcode;
    if (left(s) < count) {
        std::snprintf(why, why_size, "Xenos CP: a type-3 packet (opcode %02x, %u words) with %u left", opcode, count, left(s));
        return false;
    }
    const stream begin = s;
    auto word = [&](u32 &v) { return read(s, v, why, why_size); };
    // The packet's words not read yet: passed over, so that the next packet starts where it should.
    // (They are there: left(s) was at least `count`.)
    const auto pass_over = [&s](u32 words) { s.at = s.ring ? (s.at + words) % s.size : s.at + words; };
    auto skip_rest = [&] {
        if (const u32 taken = left(begin) - left(s); taken < count) pass_over(count - taken);
        return true;
    };
    // Bit 0: predicated on the bins (Xenia): skipped unless BIN_SELECT and BIN_MASK share a bit.
    if ((header & 1) && !(bin_select & bin_mask)) {
        ++skipped_since;
        if (draw_trace && tracing.load(std::memory_order_relaxed))
            std::fprintf(stderr, "[xenos draw] skipped by bins: opcode %02x, mask %016llx select %016llx\n", opcode,
                         static_cast<unsigned long long>(bin_mask), static_cast<unsigned long long>(bin_select));
        pass_over(count);
        return true;
    }
    // XBOX360_RESOLVE_TRACE=3 in the traced frames: every packet.
    static const bool packet_trace = test_env("XBOX360_RESOLVE_TRACE") && test_env("XBOX360_RESOLVE_TRACE")[0] == '3';
    if (packet_trace && tracing.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[xenos cp] %.3f ms packet %02x, %u words\n", trace_ms(), opcode, count);
    switch (opcode) {
        case NOP:
        case ME_INIT:
        case WAIT_FOR_IDLE:
        case CONTEXT_UPDATE:
        case INVALIDATE_STATE:
            if (opcode != NOP)
                report_unmodelled("xenos CP", "a packet taken with no effect modelled: ME_INIT, WAIT_FOR_IDLE, CONTEXT_UPDATE or INVALIDATE_STATE (by opcode)", opcode);
            pass_over(count);
            return true;
        case VIZ_QUERY: {
            // A visibility query's start or end (its id and flags in the word; Red Dead Redemption's):
            // the chip tests the draws between against depth and keeps whether any sample passed,
            // for draws predicated on it to skip. Not modelled: taken with no effect, so every one
            // counts as visible and nothing predicated on it is skipped (Xenia's default too, its
            // occlusion_query_viz off): all drawn, correct but slower.
            u32 v = 0;
            for (u32 n = 0; n < count; ++n)
                if (!word(v)) return false;
            report_unmodelled("xenos CP", "VIZ_QUERY: visibility queries not modelled: each counts as visible, nothing predicated on one skipped (by its first word's low byte)", v & 0xff);
            return true;
        }
        case INDIRECT_BUFFER:
        case INDIRECT_BUFFER_PFD: {
            u32 address = 0, dwords = 0;
            if (count != 2 || !word(address) || !word(dwords)) {
                if (count != 2) std::snprintf(why, why_size, "Xenos CP: INDIRECT_BUFFER of %u words, not 2", count);
                return false;
            }
            return indirect(address, dwords & 0xfffff, held, why, why_size);
        }
        case WAIT_REG_MEM:
        case COND_WRITE: {
            u32 info = 0, poll = 0, ref = 0, mask = 0, wait_or_reg = 0, data = 0;
            if (!word(info) || !word(poll) || !word(ref) || !word(mask) || !word(wait_or_reg)) return false;
            if (opcode == COND_WRITE && !word(data)) return false;
            const auto passes = [&](u32 value) {
                value &= mask;
                switch (info & 7) {
                    case 0: return false;
                    case 1: return value < ref;
                    case 2: return value <= ref;
                    case 3: return value == ref;
                    case 4: return value != ref;
                    case 5: return value >= ref;
                    case 6: return value > ref;
                    default: return true;
                }
            };
            u32 v = 0;
            if (info & 0x10) {
                // Waits for the renderer only where the word may be its to write: in a pending
                // resolve's destination, or a write handed to it (a fence the GPU waits on itself).
                u32 at = 0;
                if (!physical(poll, at, why, why_size)) return false;
                static const bool every_poll = test_env("XBOX360_POLL_SETTLE") != nullptr;
                bool resolve = false;
                for (const auto &p : pending) resolve |= at < p.end && at + 4 > p.begin;
                if (resolve && keep_resolves) {
                    // A kept resolve's word: its range into RAM (the poll reads it there).
                    if (!release_kept(at & ~0xfffu, (at & ~0xfffu) + 0x1000, why, why_size, 5)) return false;
                    // Its page now RAM's: nothing of a kept one's to wait for. (Halo 3 polls a word in memory an old picture had
                    // covered and the CPU had taken back; by the surface's range alone each poll waited for every draw handed
                    // over, ~10 ms a picture.)
                    resolve = false;
                    for (const auto &p : pending) resolve |= !p.kept && at < p.end && at + 4 > p.begin;
                }
                std::vector<pending_surface> polled;
                static const bool poll_log = test_env("XBOX360_POLL_LOG") != nullptr;
                if (poll_log)
                    for (const auto &p : pending)
                        if (at < p.end && at + 4 > p.begin) polled.push_back(p);
                const auto later = deferred_writes.find(at & ~3u);
                const bool theirs = every_poll || deferred_overflow || resolve || later != deferred_writes.end();
                // A word only the renderer's later write sets, to a value that passes: on the
                // hardware the CP waits until the work before that write is done, and the ring's
                // next commands run after it there anyway; passed now. (A value that does not pass
                // is waited for and read, in case the CPU writes the word meanwhile.)
                if (!every_poll && !deferred_overflow && !resolve && later != deferred_writes.end() && passes(gpu_swap(later->second, poll))) {
                    v = gpu_swap(later->second, poll);
                    ++polls_assumed;
                    static const bool count_reasons = test_env("XBOX360_WAIT_REASONS") != nullptr;
                    if (count_reasons) {
                        const std::lock_guard held(wait_reasons_lock);
                        ++wait_reasons["(not waited: a memory poll passed on the renderer's later write)"].count;
                    }
                } else {
                    // The reason by case (XBOX360_WAIT_REASONS): a pending resolve's destination, the
                    // writes list overflowed, or the renderer's later write not passing (its distance
                    // from the reference).
                    char reason[160] = "a memory poll";
                    if (resolve) std::snprintf(reason, sizeof reason, "a memory poll (in a pending resolve's destination)");
                    else if (deferred_overflow) std::snprintf(reason, sizeof reason, "a memory poll (the later writes' list overflowed)");
                    else if (later != deferred_writes.end())
                        std::snprintf(reason, sizeof reason, "a memory poll (function %u; the reference less the renderer's later write %d)", info & 7,
                                      std::clamp(static_cast<i32>(ref - (gpu_swap(later->second, poll) & mask)), -999, 999));
                    if ((theirs && !settle_pending(reason, why, why_size)) || !ram_read(poll, v, why, why_size)) return false;
                    // XBOX360_POLL_LOG=n: the first n polls that waited or read RAM, and what they found.
                    static long poll_log = test_env("XBOX360_POLL_LOG") ? std::atol(test_env("XBOX360_POLL_LOG")) : 0;
                    if (poll_log > 0 && theirs) {
                        --poll_log;
                        for (const auto &p : polled)
                            std::fprintf(stderr, "[xenos cp] poll %08x: a pending surface's, %08x to %08x, pitch %u, height %u, rectangle %u,%u %ux%u%s%s\n", poll, p.begin, p.end,
                                         p.pitch, p.height, p.rect_x, p.rect_y, p.rect_w, p.rect_h, p.kept ? ", kept" : "", p.hollow ? ", hollow" : "");
                        std::fprintf(stderr, "[xenos cp] poll %08x (function %u, reference %08x, mask %08x)%s: %s; read %08x, %s\n", poll, info & 7, ref,
                                     mask, opcode == COND_WRITE ? " a COND_WRITE" : "", theirs ? reason : "not the renderer's", v & mask,
                                     passes(v) ? "passes" : "holds");
                    }
                }
            } else if (!read_register(poll, v, why, why_size)) {
                return false;
            }
            const bool match = passes(v);
            v &= mask;
            if (opcode == WAIT_REG_MEM && draw_trace && tracing.load(std::memory_order_relaxed))
                std::fprintf(stderr, "[xenos cp] %.3f ms WAIT_REG_MEM %s %08x = %08x (mask %08x, function %u, reference %08x): %s\n",
                             trace_ms(), (info & 0x10) ? "memory" : "register", poll, v, mask, info & 7, ref, match ? "passes" : "holds");
            if (opcode == WAIT_REG_MEM) {
                if (hold_log < 0) {
                    const char *v = test_env("XBOX360_HOLD_LOG");
                    hold_log = v ? std::atol(v) : 0;
                    if (const char *comma = v ? std::strchr(v, ',') : nullptr) hold_skip = std::atol(comma + 1);
                }
                if (hold_log > 0) {
                    const auto now = std::chrono::steady_clock::now();
                    if (!match && !holding) {
                        holding = true;
                        hold_since = now;
                        hold_poll = poll;
                    } else if (match && holding && poll == hold_poll) {
                        holding = false;
                        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
                        if (hold_skip > 0) --hold_skip;
                        else {
                            --hold_log;
                            std::fprintf(stderr, "[xenos cp] held on %08x (function %u, reference %08x) %.3f ms; the last interrupt raised %.3f ms before it passed\n",
                                         poll, info & 7, ref, ms(now - hold_since), ms(now - interrupt_raised));
                        }
                    }
                }
                if (!match) {
                    held = true;
                    report_unmodelled("xenos CP", "a WAIT_REG_MEM holds the ring (tried again at each write pointer and millisecond)");
                }
                return skip_rest();
            }
            if (!match) return skip_rest();
            if (info & 0x100) return ram_write(wait_or_reg, data, why, why_size) && skip_rest();
            return write_register(wait_or_reg, data, why, why_size) && skip_rest();
        }
        case REG_RMW: {
            u32 info = 0, and_mask = 0, or_mask = 0, v = 0, other = 0;
            if (!word(info) || !word(and_mask) || !word(or_mask) || !read_register(info & 0x1fff, v, why, why_size)) return false;
            if (info >> 31) {
                if (!read_register(and_mask & 0x1fff, other, why, why_size)) return false;
                v &= other;
            } else {
                v &= and_mask;
            }
            if ((info >> 30) & 1) {
                if (!read_register(or_mask & 0x1fff, other, why, why_size)) return false;
                v |= other;
            } else {
                v |= or_mask;
            }
            return write_register(info & 0x1fff, v, why, why_size) && skip_rest();
        }
        case REG_TO_MEM: {
            u32 reg = 0, address = 0, v = 0;
            return word(reg) && word(address) && read_register(reg, v, why, why_size) && ram_write(address, v, why, why_size) && skip_rest();
        }
        case MEM_WRITE: {
            u32 address = 0;
            if (!word(address)) return false;
            for (u32 n = 1; n < count; ++n, address += 4) {
                u32 v = 0;
                if (!word(v) || !ram_write(address, v, why, why_size)) return false;
            }
            return true;
        }
        case EVENT_WRITE: {
            u32 initiator = 0;
            if (!word(initiator)) return false;
            if (count != 1) {
                std::snprintf(why, why_size, "Xenos CP: EVENT_WRITE with an address (%u words): where it writes has no source", count);
                return false;
            }
            report_unmodelled("xenos CP", "EVENT_WRITE: its event kept in VGT_EVENT_INITIATOR, no event modelled (by event)", initiator & 0x3f);
            return write_register(REG::VGT_EVENT_INITIATOR, initiator & 0x3f, why, why_size);
        }
        case EVENT_WRITE_EXT: {
            // A screen-extent event: the area previous draws touched, six 16-bit values (x and y in
            // 8-pixel units, then z) at the address, swapped by its low bits. No draw's pixels are
            // tracked: the whole range, as Xenia writes it (0-1024 for x and y, 0-1 for z), which
            // only widens what Direct3D resolves. Neither freedreno's Adreno 2xx packet list nor any
            // other source gives what the hardware writes or when it resets its extents: a capture
            // of a real console's values after a known draw would settle it.
            // Written at once: the values owe nothing to the renderer's work. Made after it (as other
            // CPU-visible writes are in real time), they landed late: Direct3D's predicated tiling
            // sets each draw's bin mask from them, and in runs of frames every draw of the lower
            // tiles kept the first tile's mask, so those tiles resolved their clear: partly drawn
            // frames, the top 240 rows of 720 alone (the dashboard's boot animation: 8 to 11 of 41
            // stills before, none after; the GUI, which composes without waiting, showed more).
            u32 initiator = 0, address = 0;
            if (count != 2 || !word(initiator) || !word(address)) {
                if (count != 2) std::snprintf(why, why_size, "Xenos CP: EVENT_WRITE_EXT of %u words, not 2", count);
                return false;
            }
            report_unmodelled("xenos CP", "EVENT_WRITE_EXT: the screen extents written as the whole range (no draw's pixels tracked; Xenia's)");
            const u32 mode = address & 3, at = address & ~3u;
            static constexpr u16 EXTENTS[6] = {0, 8192 >> 3, 0, 8192 >> 3, 0, 1};
            // Not told to the machine as a write a parked thread may wait on (port.memory_written): no CPU waits on a
            // draw's extents, and Red Dead Redemption's ~50,000 a second (three words each) ended its D3D wait's park
            // ~150,000 times a second, its core never asleep.
            quiet_writes = true;
            for (u32 n = 0; n < 3; ++n)
                if (!ram_write((at + 4 * n) | mode, u32{EXTENTS[2 * n]} | u32{EXTENTS[2 * n + 1]} << 16, why, why_size, true)) {
                    quiet_writes = false;
                    return false;
                }
            quiet_writes = false;
            return write_register(REG::VGT_EVENT_INITIATOR, initiator & 0x3f, why, why_size);
        }
        case EVENT_WRITE_ZPD: {
            // An occlusion query's sample counts (Xenia's notes, documentation only): Direct3D
            // points RB_SAMPLE_COUNT_ADDR (0x2325, by the R6xx-style map RB_COPY_* follow) at a
            // block of eight counts (total, Z fail, Z pass and stencil fail, each an A and a B
            // word, little-endian: the readers swap them), and the GPU writes its running counts
            // there. A query's samples are its end block's counts less its begin block's: Direct3D
            // marks an end block's pass counts 0xFFFFFEED first and waits for the GPU's to replace
            // them; Dishonored's own query pool (its 17559 title: marked whole at 0x82742CDC, read
            // at 0x82742B18) marks every block and takes each query's end from the next query's
            // begin, adding the pass words A and B over the blocks of each. A fixed SAMPLES in each
            // marked block (to 2026-12-09) made every one of Dishonored's queries end at none
            // passed: whatever the camera did not stand in went undrawn after its first frame (the
            // boat ride's two men among them).
            // Counted by the renderer where it can (renderer_port::counts_samples): the draws after
            // each write (core::zpd_open) in host occlusion queries, the block written when the
            // draws before it are done, as the GPU's own. Else (and with XBOX360_ZPD_SAMPLES) each
            // event adds SAMPLES drawn and passed, none failed: every query ends visible.
            u32 initiator = 0;
            if (count != 1 || !word(initiator)) {
                if (count != 1) std::snprintf(why, why_size, "Xenos CP: EVENT_WRITE_ZPD of %u words, not 1", count);
                return false;
            }
            static const bool fixed = test_env("XBOX360_ZPD_SAMPLES") != nullptr;
            const bool counted = renderer.counts_samples && renderer.flush && !fixed;
            if (!counted)
                report_unmodelled("xenos CP", "EVENT_WRITE_ZPD: occlusion queries not counted: the running counts written, 1000 samples more drawn and passed at each event, none failed (every query visible)");
            u32 block = 0;
            if (!read_register(0x2325, block, why, why_size)) return false;
            if (block) {
                constexpr u32 MARKER = 0xfffffeedu, SAMPLES = 1000;
                // XBOX360_ZPD_LOG=n[,frame]: the first n queries' blocks as the CP finds them (from that
                // frame on).
                static long zpd_log = test_env("XBOX360_ZPD_LOG") ? std::atol(test_env("XBOX360_ZPD_LOG")) : 0;
                static const u64 zpd_log_from = [] {
                    const char *e = test_env("XBOX360_ZPD_LOG");
                    const char *comma = e ? std::strchr(e, ',') : nullptr;
                    return comma ? std::strtoull(comma + 1, nullptr, 0) : 0ull;
                }();
                // XBOX360_ZPD_LOG_BLOCK=hex: only that block's (its address as the event gives it, less the
                // endian bits).
                static const u32 zpd_log_block = test_env("XBOX360_ZPD_LOG_BLOCK") ? static_cast<u32>(std::strtoul(test_env("XBOX360_ZPD_LOG_BLOCK"), nullptr, 16)) : 0;
                if (zpd_log > 0 && frame.load(std::memory_order_relaxed) >= zpd_log_from && (!zpd_log_block || (block & ~3u) == zpd_log_block)) {
                    --zpd_log;
                    std::fprintf(stderr, "[xenos zpd] frame %llu initiator %08x block %08x:", static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                                 initiator, block);
                    for (u32 n = 0; n < 8; ++n) {
                        u32 v = 0;
                        if (!ram_read(block + 4 * n, v, why, why_size)) return false;
                        std::fprintf(stderr, " %08x", v);
                    }
                    if (counted) std::fprintf(stderr, " (%u draws counted since the last%s)\n", zpd_draws, zpd_missed ? ", some not" : "");
                    else std::fprintf(stderr, " (count before %08x)\n", zpd_count);
                }
                if (counted) {
                    // Total and Z pass the samples the renderer counted (none fail, the stencil's
                    // nor Z's: not counted), written by the host GPU after the draws before it, as
                    // the Xenos writes them (the renderer's count pass, guest RAM imported), else at
                    // the draws' retirement (query_write).
                    u32 at = 0;
                    if (!physical(block, at, why, why_size)) return false;
                    // The CP's own writes into the block still waiting (late_writes) made now: Direct3D marks a query's
                    // end block by the CP just before this event, and a mark made after the GPU had written the counts
                    // left the query unfinished for ever (Batman: Arkham City after its logos; the renderer's own late
                    // writes have the same care, for Mirror's Edge: its write_after).
                    std::erase_if(late_writes, [&](const late_write &w) {
                        if (w.at < at || w.at >= at + 32) return false;
                        u8 *p = port.ram + w.at;
                        for (u32 i = 0; i < 4; ++i) p[i] = static_cast<u8>(w.word >> (8 * i));
                        deferred_writes.erase(w.at & ~3u);
                        return true;
                    });
                    query_write &z = commands.query();
                    z.at = at;
                    z.endian = block & 3;
                    z.extra = zpd_missed ? SAMPLES : 0;
                    z.frame = static_cast<u32>(frame.load(std::memory_order_relaxed));
                    // XBOX360_ZPD_COMPARE=0: written whatever stands there.
                    static const bool compare = !(test_env("XBOX360_ZPD_COMPARE") && test_env("XBOX360_ZPD_COMPARE")[0] == '0');
                    while (!zpd_waiting.empty() && (zpd_lines.full() || (zpd_waiting.front().job && (!renderer.finished || renderer.finished(renderer.context, zpd_waiting.front().job)))))
                        zpd_waits_no_more();
                    z.compare = compare && u64{at} + 32 <= port.ram_size;
                    z.earlier = zpd_waits_over(at);
                    if (z.compare) {
                        // (Read as the CP reads: what a kept resolve still owes these bytes is in RAM then.)
                        for (u32 n = 0, v = 0; n < 8; ++n)
                            if (!ram_read((block & ~3u) + 4 * n, v, why, why_size)) return false;
                        std::memcpy(z.was.data(), port.ram + at, 32);
                    }
                    zpd_waits(at);
                    zpd_open = zpd_unhanded = jobs_unsettled = true;
                    zpd_missed = false;
                    zpd_draws = 0;
                    if (batch_full() && !hand_over(false, why, why_size)) return false;
                    return write_register(REG::VGT_EVENT_INITIATOR, initiator & 0x3f, why, why_size);
                }
                // XBOX360_ZPD_SAMPLES=n (a bisecting aid): n samples each event, not 1000.
                static const u32 step = test_env("XBOX360_ZPD_SAMPLES") ? static_cast<u32>(std::strtoul(test_env("XBOX360_ZPD_SAMPLES"), nullptr, 0)) : SAMPLES;
                zpd_count += step;
                // Never the marker as the CPU reads it, or the query would look unfinished.
                if (std::byteswap(gpu_swap(zpd_count, block)) == MARKER) zpd_count += step;
                const std::array<u32, 8> out{zpd_count, 0, 0, 0, zpd_count, 0, 0, 0};
                // XBOX360_ZPD_NOW=1 (a bisecting aid): the counts in RAM at once, not after the
                // renderer's work before them.
                static const bool now = test_env("XBOX360_ZPD_NOW") != nullptr;
                for (u32 n = 0; n < 8; ++n)
                    if (!ram_write(block + 4 * n, out[n], why, why_size, now)) return false;
            }
            return write_register(REG::VGT_EVENT_INITIATOR, initiator & 0x3f, why, why_size);
        }
        case EVENT_WRITE_SHD: {
            u32 initiator = 0, address = 0, v = 0;
            if (!word(initiator) || !word(address) || !word(v)) return false;
            if (initiator >> 31) {
                // Its counter in place of the value: the GPU's clock count, a guess the guest's use
                // fits (no source documents the counter; Xenia's notes guess a vertical blank count).
                // The 17559 dashboard's Direct3D (in XAM) writes it at each frame's start and end
                // into a ring (0xDEADBEEF as the packet's value), takes end less start as the
                // frame's GPU time, and subtracts that from a GPU performance counter's delta over
                // the frame, so it counts what those count: GPU clocks.
                if (!port.gpu_clocks) {
                    std::snprintf(why, why_size, "Xenos CP: EVENT_WRITE_SHD writing its counter (initiator %08x, to %08x): no GPU clock connected",
                                  initiator, address);
                    return false;
                }
                report_unmodelled("xenos CP", "EVENT_WRITE_SHD's counter (initiator bit 31): the GPU's 500 MHz clock count, low 32 bits (inferred from its use)");
                v = static_cast<u32>(port.gpu_clocks(port.context));
            } else {
                // The shaders' done event: nothing is drawn, so done at once, and its value written.
                report_unmodelled("xenos CP", "EVENT_WRITE_SHD: the shaders done at once (nothing drawn), the value written");
            }
            return write_register(REG::VGT_EVENT_INITIATOR, initiator & 0x3f, why, why_size) && ram_write(address, v, why, why_size) && skip_rest();
        }
        case SET_CONSTANT:
        case LOAD_ALU_CONSTANT: {
            u32 first = 0, address = 0, dwords = 0, base = 0;
            if (opcode == LOAD_ALU_CONSTANT) {
                if (!word(address)) return false;
                address &= 0x3fffffff;
            }
            if (!word(first)) return false;
            if (opcode == LOAD_ALU_CONSTANT && !word(dwords)) return false;
            if (!constant_base((first >> 16) & 0xff, base)) {
                std::snprintf(why, why_size, "Xenos CP: %s of type %u: not one of the five known", opcode == SET_CONSTANT ? "SET_CONSTANT" : "LOAD_ALU_CONSTANT", (first >> 16) & 0xff);
                return false;
            }
            u32 index = base + (first & 0x7ff);
            if (opcode == SET_CONSTANT) return write_registers(s, index, count - 1, why, why_size);
            if (base == 0x4000 && load_coming(address, index - base, dwords & 0xfff)) return skip_rest();
            if (!land_pending(address, 4 * (dwords & 0xfff), "constants loaded from memory", why, why_size)) return false;
            if (const u32 n = dwords & 0xfff; n && !(address & 3) && port.ram && u64{address} + 4ull * n <= port.ram_size) {
                stream there{address, 0, 0, n, 2, false, words_of(address, n)}; // (all at once, as the ring's)
                return write_registers(there, index, n, why, why_size) && skip_rest();
            }
            for (u32 n = 0; n < (dwords & 0xfff); ++n, ++index) {
                u32 v = 0;
                if (!ram_read((address + 4 * n) | 2, v, why, why_size) || !write_register(index, v, why, why_size)) return false;
            }
            return skip_rest();
        }
        case SET_CONSTANT2:
        case SET_SHADER_CONSTANTS: {
            u32 first = 0;
            if (!word(first)) return false;
            return write_registers(s, first & 0xffff, count - 1, why, why_size);
        }
        case IM_LOAD:
        case IM_LOAD_IMMEDIATE: {
            u32 first = 0, start_size = 0;
            if (!word(first) || !word(start_size)) return false;
            const u32 type = opcode == IM_LOAD ? first & 3 : first;
            if (type > 1 || (start_size >> 16)) {
                std::snprintf(why, why_size, "Xenos CP: %s of shader type %u from %u: only vertex (0) and pixel (1) from 0 are known",
                              opcode == IM_LOAD ? "IM_LOAD" : "IM_LOAD_IMMEDIATE", type, start_size >> 16);
                return false;
            }
            // The shader's words, for the renderer: from the packet, or from memory (IM_LOAD; read as
            // 8-in-32 words, as the ring's are: no source gives its swap).
            if (opcode == IM_LOAD_IMMEDIATE && (start_size & 0xffff) > count - 2) {
                std::snprintf(why, why_size, "Xenos CP: IM_LOAD_IMMEDIATE of %u words in a packet of %u", start_size & 0xffff, count);
                return false;
            }
            // One met before, its words still those: that one, not copied, hashed and looked for again (each draw loads two).
            const u32 length_words = start_size & 0xffff, from = first & ~3u;
            if (opcode == IM_LOAD && !land_pending(from, 4 * length_words, "a shader loaded from memory", why, why_size)) return false;
            const u8 *lies = opcode == IM_LOAD_IMMEDIATE ? in_place(s, length_words)
                             : port.ram && u64{from} + 4ull * length_words <= port.ram_size ? port.ram + from : nullptr;
            const u32 swap_as = opcode == IM_LOAD_IMMEDIATE ? s.swap & 3 : 2;
            if (swap_as != 2 || !length_words) lies = nullptr;
            met_shader &met = met_shaders[lies ? ((static_cast<u64>(lies - port.ram) >> 2) * 0x9E3779B97F4A7C15ull ^ type) >> 54 : 0];
            if (lies && met.shader && met.lies == lies && met.type == type && met.shader->words.size() == length_words) {
                if (!std::memcmp(lies, met.bytes.get(), size_t{4} * length_words)) {
                    if (loaded[type] != met.shader) loaded[type] = met.shader;
                    if (opcode == IM_LOAD_IMMEDIATE) s.at = s.ring ? (s.at + length_words) % s.size : s.at + length_words;
                    return skip_rest();
                }
            }
            std::vector<u32> words(length_words);
            for (u32 &w : words) {
                if (opcode == IM_LOAD_IMMEDIATE) {
                    if (!word(w)) return false;
                } else if (!ram_read((first & ~3u) + 4 * static_cast<u32>(&w - words.data()) | 2, w, why, why_size)) {
                    return false;
                }
            }
            if (opcode == IM_LOAD) report_unmodelled("xenos CP", "IM_LOAD from memory: its words read as 8-in-32 (inferred)");
            std::array<u32, 6> head{};
            for (size_t i = 0; i < head.size() && i < words.size(); ++i) head[i] = words[i];
            const size_t length = words.size();
            loaded[type] = load_shader(type == 1, std::move(words));
            if (lies) {
                met = {lies, type, loaded[type], std::make_unique_for_overwrite<u8[]>(size_t{4} * length_words)};
                for (u32 n = 0; loaded[type] && n < length_words; ++n) { // (the words read above, not memory again: it may have been written since)
                    const u32 v = gpu_swap(loaded[type]->words[n], 2);
                    std::memcpy(met.bytes.get() + 4 * n, &v, 4);
                }
            }
            // A shader that does not parse: where it came from, said at its load (the draw that meets it stops the
            // machine later). Far Cry 3 now and then loads one of zeros or garbage words.
            if (loaded[type] && !loaded[type]->parsed) {
                static std::atomic<u32> told{0};
                if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
                    std::fprintf(stderr, "[xenos cp] frame %llu: a %s shader that does not parse, %s %zu words%s%08x; its first words %08x %08x %08x %08x %08x %08x: %s\n",
                                 static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), type ? "pixel" : "vertex",
                                 opcode == IM_LOAD ? "IM_LOAD of" : "IM_LOAD_IMMEDIATE of", length, opcode == IM_LOAD ? " from " : " in the packet; type word ",
                                 opcode == IM_LOAD ? first & ~3u : first, head[0], head[1], head[2], head[3], head[4], head[5], loaded[type]->refused);
                    if (opcode == IM_LOAD) {
                        const auto began = std::chrono::steady_clock::now();
                        for (const u32 wait_ms : {0u, 1u, 20u}) {
                            if (wait_ms) std::this_thread::sleep_until(began + std::chrono::milliseconds(wait_ms));
                            std::vector<u32> again(length);
                            bool read = true;
                            char error[240];
                            for (size_t n = 0; n < length && read; ++n) read = ram_read(from + 4 * static_cast<u32>(n) | 2, again[n], error, sizeof error);
                            size_t differ = 0, first_differ = 0;
                            for (size_t n = length; n-- > 0;)
                                if (again[n] != loaded[type]->words[n]) ++differ, first_differ = n;
                            std::fprintf(stderr, "[xenos cp]   read again after %.1f ms: %zu words differ%s%s\n",
                                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count(), differ,
                                         differ ? (", the first at " + std::to_string(first_differ)).c_str() : "",
                                         differ ? parse_shader(type == 1, std::move(again))->parsed ? "; they parse now" : "; still not one" : "");
                        }
                        if (port.page_story)
                            for (u32 page = from & ~4095u; page < from + 4 * static_cast<u32>(length); page += 4096) {
                                char story[1024];
                                port.page_story(port.context, page, story, sizeof story);
                                std::fprintf(stderr, "[xenos cp]   %s\n", story);
                            }
                    }
                }
            }
            return skip_rest();
        }
        case SET_BIN_MASK_LO: case SET_BIN_MASK_HI: case SET_BIN_SELECT_LO: case SET_BIN_SELECT_HI: {
            u32 v = 0;
            if (!word(v)) return false;
            u64 &target = opcode <= SET_BIN_MASK_HI ? bin_mask : bin_select;
            const u32 shift = (opcode == SET_BIN_MASK_HI || opcode == SET_BIN_SELECT_HI) ? 32 : 0;
            target = (target & ~(0xffffffffull << shift)) | (u64{v} << shift);
            return skip_rest();
        }
        case SET_BIN_MASK:
        case SET_BIN_SELECT: {
            u32 hi = 0, lo = 0;
            if (!word(hi) || !word(lo)) return false;
            (opcode == SET_BIN_MASK ? bin_mask : bin_select) = (u64{hi} << 32) | lo;
            return skip_rest();
        }
        case INTERRUPT: {
            // Generated from the command stream: the graphics interrupt at the CPUs the word names,
            // a bit each (Xenia's reading). Direct3D first puts a callback and its argument in
            // SCRATCH_REG4-5 and SCRATCH_REG0's writeback, and waits for its handler to clear it.
            u32 mask = 0;
            if (!word(mask)) return false;
            if (!port.interrupt) {
                std::snprintf(why, why_size, "Xenos CP: INTERRUPT (%08x) with no interrupt line connected", mask);
                return false;
            }
            if (draw_trace && tracing.load(std::memory_order_relaxed)) std::fprintf(stderr, "[xenos cp] %.3f ms INTERRUPT %08x\n", trace_ms(), mask);
            // With work handed to the renderer not done yet: raised once it is (raise_late, at each
            // run and tick), the ring going on meanwhile, as the CP goes on past it on the hardware
            // (its callback sees what came before it done either way). Waiting for the renderer here
            // held the ring ~20 ms at a time, 13 times a second at BioShock Infinite's menu.
            // XBOX360_INTERRUPT_SETTLE=1: waited for, as before.
            // XBOX360_INTERRUPT_HOLD_US=n (16000 by default; 0 raises it at once): in real time an
            // INTERRUPT waits for the renderer to finish the work before it, as the chip's comes once
            // its GPU reaches it, but n microseconds of machine time at most (a renderer compiling
            // pipelines must not hold a game's watchdog off). Deus Ex frees last frame's GPU buffers
            // once its swap callback (an INTERRUPT's) and its render job's start have both come; with
            // the INTERRUPT at once the frees met the job's allocations (a corrupted list, bug check
            // 1Eh at its load, now and then).
            // It waits for the work before it that a CPU can see: the jobs that write RAM (ram_job), not
            // draws into EDRAM (Far Cry 3 calls back ~35 times a frame between draws; each waiting for
            // every draw before it held its ring ~2.5 ms, two-thirds of its time, 7.5 pictures a second).
            // XBOX360_INTERRUPT_WAIT_ALL=1: for every job before it, as before 2026-12-14.
            static const u64 hold_us = test_env("XBOX360_INTERRUPT_HOLD_US") ? std::strtoull(test_env("XBOX360_INTERRUPT_HOLD_US"), nullptr, 0) : 16000;
            static const bool wait_all = test_env("XBOX360_INTERRUPT_WAIT_ALL") && test_env("XBOX360_INTERRUPT_WAIT_ALL")[0] == '1';
            // Not for a query's result alone (XBOX360_INTERRUPT_QUERIES=1: for those too): a game reads them by
            // GetData, behind a fence, which waits for them (late_writes). Far Cry 3 calls back ~50 times a second
            // after occlusion queries; each waited ~10 ms for the GPU to reach them, its ring held half the time.
            static const bool queries = test_env("XBOX360_INTERRUPT_QUERIES") && test_env("XBOX360_INTERRUPT_QUERIES")[0] == '1';
            if (prompt_interrupts() && hold_us && port.gpu_clocks && renderer.finished) {
                if (jobs_unsettled && (wait_all || (queries ? batch_writes_ram() : batch_has_sync())) && !flush_batch(6)) return false;
                const u64 job = wait_all ? pending_job : queries ? ram_job : sync_job;
                late_interrupts.push_back({job, mask, port.gpu_clocks(port.context) + hold_us * 500,
                                           static_cast<u8>(renderer.finished(renderer.context, job) ? 0 : wait_all ? 4 : queries ? ram_job_kind : sync_job_kind),
                                           counter_now()});
                return raise_late(why, why_size) && skip_rest();
            }
            if (prompt_interrupts() && late_interrupts.empty()) {
                interrupt_raised = std::chrono::steady_clock::now();
                cpu_int_status.fetch_or(mask, std::memory_order_acq_rel);
                note_int('R', mask);
                return port.interrupt(port.context, mask, why, why_size) && skip_rest();
            }
            static const bool settle_first = test_env("XBOX360_INTERRUPT_SETTLE") != nullptr;
            if (!settle_first && jobs_unsettled && async_resolves.load(std::memory_order_relaxed) && renderer.finished) {
                if (!flush_batch(6)) return false;
                late_interrupts.push_back({pending_job, mask});
                return raise_late(why, why_size) && skip_rest();
            }
            if (!settle_pending("an interrupt", why, why_size) || !raise_late(why, why_size)) return false;
            cpu_int_status.fetch_or(mask, std::memory_order_acq_rel);
            note_int('R', mask);
            return port.interrupt(port.context, mask, why, why_size) && skip_rest();
        }
        case DRAW_INDX:
        case DRAW_INDX_2: {
            // DRAW_INDX: a visibility query's ID, then the initiator; DRAW_INDX_2: the initiator.
            u32 initiator = 0, dma_base = 0, dma_size = 0;
            if (opcode == DRAW_INDX && !word(initiator)) return false;
            if (!word(initiator)) return false;
            // Indices from memory: VGT_DMA_BASE, VGT_DMA_SIZE follow (Xenia's layout).
            if (((initiator >> 6) & 3) == 0 && (!word(dma_base) || !word(dma_size))) return false;
            if (!renderer.flush) {
                report_unmodelled("xenos CP", "a draw: not drawn, no renderer attached (by opcode)", opcode);
                return skip_rest();
            }
            return draw(initiator, dma_base, dma_size, why, why_size) && skip_rest();
        }
        default:
            std::snprintf(why, why_size, "Xenos CP: type-3 opcode %02x (%u words, header %08x) is not modelled", opcode, count, header);
            return false;
    }
}

bool core::request_capture(const char *path, u32 frames, bool pictures) {
    if (capture_asked.load(std::memory_order_acquire) || capture_running.load(std::memory_order_acquire) || !frames) return false;
    std::snprintf(capture_path, sizeof capture_path, "%s", path);
    capture_frames = frames;
    capture_pictures = pictures;
    capture_flip.store(0, std::memory_order_relaxed);
    capture_running.store(true, std::memory_order_relaxed);
    capture_asked.store(true, std::memory_order_release);
    return true;
}

bool core::draw(u32 initiator, u32 dma_base, u32 dma_size, char *why, size_t why_size) {
    const u64 now = frame.load(std::memory_order_relaxed);
    const auto finished = [&](bool failed, const char *result) {
        std::snprintf(capture_result, sizeof capture_result, "%s", result);
        capture_failed.store(failed, std::memory_order_relaxed);
        capture_running.store(false, std::memory_order_relaxed);
        capture_finished.fetch_add(1, std::memory_order_release);
    };
    // XBOX360_CAPTURE_EVERY=every,frames[,offset] (a test aid): a frontend's capture of `frames` frames asked for at
    // `offset` into every `every` frames, as the headless runner asks for its last pictures' (kc_<frame>.x3d in the
    // working folder): what a capture does to the pictures round it, many times in one run.
    // A fourth number, 1: the game's own pictures, as the frontend asks for them.
    static const std::array<u64, 4> capture_test = [] {
        std::array<u64, 4> v{};
        if (const char *e = test_env("XBOX360_CAPTURE_EVERY")) {
            char *end{};
            v[0] = std::strtoull(e, &end, 10);
            for (size_t i = 1; i < v.size() && *end == ','; ++i) v[i] = std::strtoull(end + 1, &end, 10);
        }
        return v;
    }();
    // XBOX360_CP_STALL=every,ms[,offset] (a test aid): the command processor asleep `ms` milliseconds at its first draw of
    // the frame `offset` into every `every` frames, with nothing else changed: a halt in the middle of a picture, as a
    // draw waiting for its pipeline makes, to see what the pictures after it show.
    static const std::array<u64, 3> stall_test = [] {
        std::array<u64, 3> v{};
        if (const char *e = test_env("XBOX360_CP_STALL")) {
            char *end{};
            v[0] = std::strtoull(e, &end, 10);
            if (*end == ',') v[1] = std::strtoull(end + 1, &end, 10);
            if (*end == ',') v[2] = std::strtoull(end + 1, &end, 10);
        }
        return v;
    }();
    static u64 stall_test_last = ~0ull;
    if (stall_test[0] && stall_test[1] && now >= stall_test[0] && now % stall_test[0] == stall_test[2] % stall_test[0] && now != stall_test_last) {
        stall_test_last = now;
        std::this_thread::sleep_for(std::chrono::milliseconds(stall_test[1]));
        std::fprintf(stderr, "[xenos CP] frame %llu: asleep %llu ms (XBOX360_CP_STALL)\n", static_cast<unsigned long long>(now),
                     static_cast<unsigned long long>(stall_test[1]));
    }
    static u64 capture_test_last = ~0ull;
    if (capture_test[0] && capture_test[1] && now >= capture_test[0] && now % capture_test[0] == capture_test[2] % capture_test[0] &&
        now != capture_test_last && !dumper) {
        capture_test_last = now;
        char path[64];
        std::snprintf(path, sizeof path, "kc_%llu.x3d", static_cast<unsigned long long>(now));
        request_capture(path, static_cast<u32>(capture_test[1]), capture_test[3] != 0);
    }
    // A frontend's capture asked for: a dump from the next frame (any dump running ends first).
    if (capture_asked.exchange(false, std::memory_order_acquire)) {
        dumper.reset();
        auto d = std::make_unique<dump_writer>();
        std::string error;
        d->pictures = capture_pictures ? capture_frames : 0;
        if (d->open(std::string(capture_path), now + 1, capture_pictures ? 0 : capture_frames, std::string{}, REG::REGISTER_COUNT, error)) {
            if (capture_pictures)
                std::fprintf(stderr, "[xenos dump] capturing %u of the game's pictures from frame %llu to %s\n", capture_frames,
                             static_cast<unsigned long long>(now + 1), capture_path);
            else
                std::fprintf(stderr, "[xenos dump] capturing frames %llu-%llu to %s\n", static_cast<unsigned long long>(now + 1),
                             static_cast<unsigned long long>(now + capture_frames), capture_path);
            dumper = std::move(d);
            dumper->frontend = true;
            dumper->waiting = capture_pictures, dumper->waiting_from = now;
        } else {
            finished(true, error.c_str());
        }
    }
    // A frontend's capture past 4 GB: stopped, whatever its frames (a capture never fills the disk).
    if (dumper && dumper->frontend && dumper->bytes() > (4ull << 30)) {
        std::fprintf(stderr, "[xenos dump] %s: over 4 GB, stopped (%llu events)\n", dumper->path.c_str(),
                     static_cast<unsigned long long>(dumper->events));
        dumper.reset();
        finished(true, "the capture grew past 4 GB and was stopped");
    }
    const u64 shown = pictures_shown.load(std::memory_order_relaxed);
    if (dumper && (dumper->over(now) || dumper->pictures_over(now, shown))) {
        // Its frames dumped: closed (a frontend's capture told it is done).
        std::fprintf(stderr, "[xenos dump] %s: %llu events; %llu of %llu reads changed between the capture's read and the packet's end (dumped as read)\n",
                     dumper->path.c_str(), static_cast<unsigned long long>(dumper->events), static_cast<unsigned long long>(dumper->reads_changed),
                     static_cast<unsigned long long>(dumper->reads_total));
        if (dumper->frontend) finished(false, dumper->path.c_str());
        dumper.reset();
    }
    // XBOX360_KEEP_PAUSE=every,frames[,offset] (a test aid): keeping paused for `frames` frames of every `every`, from
    // `offset` into each, as a dump's start pauses it (every kept resolve put into RAM, the resolves after it read back)
    // but with no dump: to see what a capture's beginning does to the pictures after it, many times in one run.
    static const std::array<u64, 3> pause_test = [] {
        std::array<u64, 3> v{};
        if (const char *e = test_env("XBOX360_KEEP_PAUSE")) {
            char *end{};
            v[0] = std::strtoull(e, &end, 10);
            if (*end == ',') v[1] = std::strtoull(end + 1, &end, 10);
            if (*end == ',') v[2] = std::strtoull(end + 1, &end, 10);
        }
        return v;
    }();
    const bool test_pause = pause_test[0] && now >= pause_test[0] && (now + pause_test[0] - pause_test[2] % pause_test[0]) % pause_test[0] < pause_test[1];
    // A dump running: nothing kept on the GPU (its replay reads RAM as the dump has it), the kept
    // resolves put into RAM as it begins.
    if (const bool paused = (dumper && dumper->wanted(now)) || test_pause; keep_resolves && paused != keep_paused) {
        keep_paused = paused;
        if (test_pause && keep_paused) std::fprintf(stderr, "[xenos CP] frame %llu: keeping paused (XBOX360_KEEP_PAUSE)\n", static_cast<unsigned long long>(now));
        if (keep_paused && !release_kept(0, ~0u, why, why_size, 1)) return false;
    }
    const auto picture_ended = [&] {
        return last_resolve.second && dumper->ends.resolved({file[CTX::RB_COPY_DEST_BASE] & 0x1ffff000u, last_resolve.second, file[CTX::RB_COPY_CONTROL] & 7});
    };
    if (dumper && dumper->waiting) {
        // Until a picture of the game's ends: the capture's first packet is the next one's first.
        const u64 count = flips.load(std::memory_order_acquire);
        dumper->ends.flipped(count, front_address.load(std::memory_order_relaxed), front_bytes.load(std::memory_order_relaxed));
        last_resolve = {};
        const bool ran = draw_packet(initiator, dma_base, dma_size, why, why_size);
        const bool ended = picture_ended();
        if (ended || now >= dumper->waiting_from + dump_writer::LEARN_WAIT) {
            dumper->waiting = false;
            // (The picture just ended has its flip before the first captured one's.)
            capture_flip.store(count + (ended ? 2 : 1), std::memory_order_release);
            if (!ended) std::fprintf(stderr, "[xenos dump] %s: where the game's pictures end is not known: it begins within one\n", dumper->path.c_str());
        }
        return ran;
    }
    if (!dumper || !dumper->wanted(now)) return draw_packet(initiator, dma_base, dma_size, why, why_size);
    if (!dumper->seeded) {
        // EDRAM as the dump begins, for its replay (edram_seeds): all before it drawn and its
        // resolves in RAM, then the renderer's targets written beside the dump.
        dumper->seeded = true;
        dumper->shown_from = dumper->shown_last = shown, dumper->frame_from = now;
        dump_written.clear();
        // XBOX360_TARGET_DUMP_AT_DUMP=1: the target dumps' draws counted from the dump's first, as its replay counts
        // them: the live run's targets and the replay's at the same draws, to compare.
        if (test_env("XBOX360_TARGET_DUMP_AT_DUMP")) {
            dump_draws_from(captured_draws());
            std::fprintf(stderr, "[xenos dump] target dumps' draws counted from live draw %ld\n", captured_draws());
        }
        dumper->base_serial = resolve_serial;
        if (renderer.snapshot) {
            if (!finish_commands(why, why_size)) return false;
            // XBOX360_DUMP_RAM=1: RAM as it begins too (DUMP_RAM), everything before it drawn and resolved into it (a few
            // hundred MB). Without it a replay starts from zeros and the bytes each event read: what it reads besides
            // those it reports (xenos-replay's protected RAM), each a read the capture should note.
            static const bool dump_ram = test_env("XBOX360_DUMP_RAM") && test_env("XBOX360_DUMP_RAM")[0] == '1';
            if (dump_ram) dumper->seed_ram(port.ram, port.ram_size);
            char failed[256] = {};
            const std::string seeds = dumper->path + ".seeds";
            // XBOX360_DUMP_SEEDS=0[,n] (a test aid): no snapshot taken (the dump's replay starts from an empty EDRAM), and
            // with n the command processor asleep n ms in its place: the snapshot's halt without its copies.
            static const bool no_seeds = test_env("XBOX360_DUMP_SEEDS") && test_env("XBOX360_DUMP_SEEDS")[0] == '0';
            static const long seeds_sleep_ms = [] {
                const char *e = test_env("XBOX360_DUMP_SEEDS");
                const char *c = e ? std::strchr(e, ',') : nullptr;
                return c ? std::atol(c + 1) : 0l;
            }();
            const auto snapshot_from = std::chrono::steady_clock::now();
            const auto snapshot_ms = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - snapshot_from).count(); };
            if (no_seeds) {
                if (seeds_sleep_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(seeds_sleep_ms));
                std::fprintf(stderr, "[xenos dump] no seeds taken for %s (XBOX360_DUMP_SEEDS=0; %.1f ms asleep in their place)\n", dumper->path.c_str(), snapshot_ms());
            } else if (renderer.snapshot(renderer.context, seeds.c_str(), failed, sizeof failed))
                std::fprintf(stderr, "[xenos dump] EDRAM as the dump begins: %s (the snapshot took %.1f ms)\n", seeds.c_str(), snapshot_ms());
            else
                std::fprintf(stderr, "[xenos dump] no seeds for %s: %s\n", dumper->path.c_str(), failed);
        } else {
            report_unmodelled("xenos dump", "a dump's seeds (EDRAM as it begins): the renderer takes no snapshot; its replay starts from zeros");
        }
    }
    // Dumped (xenos_dump.h): its inputs, then what it read once it has run.
    const auto words = [&](u32 n) { return loaded[n] ? std::span<const u32>(loaded[n]->words) : std::span<const u32>(); };
    dumper->set_ram(port.ram, port.ram_size);
    dumper->begin(now, file.data(), words(0), words(1), initiator, dma_base, dma_size, front_address.load(std::memory_order_relaxed));
    // The destinations still pending as it begins (their bytes not RAM's yet): not dumped as RAM holds them.
    // XBOX360_DUMP_OWNED=0: dumped (as before 2026-12-14).
    static const bool leave_owned = [] {
        const char *v = test_env("XBOX360_DUMP_OWNED");
        return !v || v[0] != '0';
    }();
    std::vector<std::pair<u32, u32>> owned;
    auto &log = jsm::g_ram_write_log;
    if (renderer.retired_serial) {
        const u64 retired = renderer.retired_serial(renderer.context);
        // (Those it finds retired, dropped first as draw_packet would: the count the packet's capture sees.)
        u32 live = 0;
        for (const auto &p : pending) live += !(p.serial && p.serial <= retired && !p.kept);
        dumper->note_retired(retired > dumper->base_serial ? retired - dumper->base_serial : 0, live);
    }
    if (leave_owned) {
        // Those the renderer has put in RAM since are pending no more (as draw_packet finds next, here first): their
        // bytes are RAM's, dumped. Without this a dump's first packet left out all that finish_commands had just settled.
        if (!pending.empty() && renderer.retired_serial) {
            const u64 retired = renderer.retired_serial(renderer.context);
            pending.erase_if([&](const pending_surface &p) { return p.serial && p.serial <= retired && !p.kept; });
            retired_seen = std::max(retired_seen, retired);
            constants_landed(retired);
        }
        for (const auto &p : pending)
            if (p.end > p.begin) owned.emplace_back(p.begin, static_cast<u32>(std::min<u64>(p.end - p.begin, 0xffffffffu)));
        // And those the dump's resolves wrote that the CPU has not written since (the RAM write log's word): the
        // replay's resolves make them. Without the log, dumped as RAM holds them.
        // Each stamped once it is pending no more (its bytes put into RAM by the renderer, which the log counts as a
        // write): from then on, the CPU's writes alone.
        if (log.active() && !textures.session_open) log.begin_session(), textures.session_open = true;
        for (auto &d : dump_written)
            if (!d.stamp && std::none_of(pending.begin(), pending.end(), [&](const pending_surface &p) {
                    return u64{p.begin} < u64{d.begin} + d.bytes && u64{d.begin} < p.end;
                }))
                d.stamp = coherence::source_check::log_watch(port.ram, port.ram_size, d.begin, d.bytes), d.stamped = true;
        std::erase_if(dump_written, [&](const dump_resolved &d) {
            return !log.in_session() || (d.stamped && (!d.stamp || !log.unwritten(port.ram + d.begin, d.bytes, d.stamp)));
        });
        for (const auto &d : dump_written) owned.emplace_back(d.begin, d.bytes);
    }
    last_resolve = {};
    const bool ran = draw_packet(initiator, dma_base, dma_size, why, why_size);
    if (dumper->pictures && picture_ended()) dumper->note_picture(++dumper->pictures_done);
    dumper->finish(port.ram, port.ram_size, ran, why, owned);
    if (dumper->pictures && dumper->pictures_done >= dumper->pictures) {
        std::fprintf(stderr, "[xenos dump] %s: %u pictures, %llu events\n", dumper->path.c_str(), dumper->pictures_done,
                     static_cast<unsigned long long>(dumper->events));
        if (dumper->frontend) finished(false, dumper->path.c_str());
        dumper.reset();
        return ran;
    }
    if (leave_owned && last_resolve.second && u64{last_resolve.first} + last_resolve.second <= port.ram_size && log.active())
        dump_written.push_back({last_resolve.first, last_resolve.second, 0, false});
    return ran;
}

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

// A draw packet's draw or resolve: a memory export first where its vertex shader makes one, then
// recorded (capture) and handed to the renderer as batches fill or a resolve needs.
bool core::draw_packet(u32 initiator, u32 dma_base, u32 dma_size, char *why, size_t why_size) {
    // A vertex shader that exports to memory: its exports made here, in the ring's order, after
    // the resolves and writes before them (xenos_export.h).
    // XBOX360_EXPORT_ON_CPU=1: every memory export made by the CPU, as before 2026-12-10;
    // XBOX360_EXPORT_VERIFY=1: by both, the GPU's compared with the CPU's when its batch retires.
    static const bool exports_on_cpu = test_env("XBOX360_EXPORT_ON_CPU") != nullptr;
    static const bool exports_verify = test_env("XBOX360_EXPORT_VERIFY") != nullptr;
    bool exported_on_gpu = false;
    if (constants_coming && loaded[0] && loaded[0]->parsed && loaded[0]->program.memory_export &&
        !constants_here(loaded[0].get(), "constants of a memory export's, themselves another's result", why, why_size))
        return false;
    if (loaded[0] && loaded[0]->parsed && loaded[0]->program.memory_export && !exports_on_cpu && async_resolves.load(std::memory_order_relaxed) &&
        !gpu_export(initiator, dma_base, dma_size, exports_verify, exported_on_gpu, why, why_size))
        return false;
    if (loaded[0] && loaded[0]->parsed && loaded[0]->program.memory_export && (!exported_on_gpu || exports_verify)) {
        // Only for the GPU's work whose results it reads or writes over (touch, below), not for every draw before it, whose
        // inputs were copied as they were recorded: Halo 3 updates its particles by ~40 such draws a picture, the first of
        // them waiting ~9 ms. XBOX360_EXPORT_SETTLE=1: for all of it, as before 2026-12-15.
        static const bool settle_all = test_env("XBOX360_EXPORT_SETTLE") != nullptr;
        const bool unsettled = jobs_unsettled;
        if ((settle_all || exports_verify) && jobs_unsettled && !settle_pending("a memory export", why, why_size)) return false;
        export_run er;
        er.vs = &loaded[0]->program;
        er.met = UCODE::guards_met(loaded[0]->program, std::span<const u32, UCODE::BOOL_COUNT>(file.data() + UCODE::BOOL_BASE, UCODE::BOOL_COUNT));
        er.file = file.data();
        er.ram = port.ram;
        er.ram_size = port.ram_size;
        er.initiator = initiator;
        er.dma_base = dma_base;
        er.dma_size = dma_size;
        // Its reads and writes are RAM's: kept resolves where it reads (its indices and streams)
        // and where each export writes put there first (export_run::touch).
        // A resolve or export of the GPU's still to land there is waited for.
        er.touch_context = this;
        er.touch = [](void *c, u32 at, u32 bytes, char *why, size_t why_size) {
            auto &self = *static_cast<core *>(c);
            for (const auto &p : self.pending)
                if (!p.kept && at < p.end && u64{at} + bytes > p.begin) {
                    if (!self.settle_pending("a memory export (over a pending resolve's destination)", why, why_size)) return false;
                    break;
                }
            if (self.keep_resolves)
                for (const auto &p : self.pending)
                    if (p.kept && at < p.end && u64{at} + bytes > p.begin && any_page_kept(std::max<u64>(at, p.begin), std::min<u64>(u64{at} + bytes, p.end)))
                        return self.release_kept(at & ~0xfffu, static_cast<u32>(std::min<u64>((u64{at} + bytes + 0xfff) & ~u64{0xfff}, 0xffffffffu)),
                                                 why, why_size, 2);
            return true;
        };
        std::vector<std::pair<u32, u32>> written;
        u64 vertices = 0;
        // XBOX360_EXPORT_LOG=from (a debugging aid): each memory export draw from that frame on, its frame, what it wrote,
        // the textures it read, and the kept resolves it put into RAM (their bytes), the first 3,000.
        static const u64 export_log_from = test_env("XBOX360_EXPORT_LOG") ? std::strtoull(test_env("XBOX360_EXPORT_LOG"), nullptr, 0) : ~0ull;
        const bool export_log = frame.load(std::memory_order_relaxed) >= export_log_from;
        static u32 export_logged = 0;
        const u64 released_before = kept_release_bytes.load(std::memory_order_relaxed);
        const bool waited = unsettled && !jobs_unsettled;
        static thread_local double touch_ms = 0;
        touch_ms = 0;
        if (export_log && er.touch) {
            // The releases' own time, measured around the touch.
            static auto inner = er.touch;
            inner = er.touch;
            er.touch = [](void *c, u32 at, u32 bytes, char *why, size_t why_size) {
                const auto t0 = std::chrono::steady_clock::now();
                const bool ok = inner(c, at, bytes, why, why_size);
                touch_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                return ok;
            };
        }
        const auto export_from = std::chrono::steady_clock::now();
        if (!run_memory_exports(er, written, vertices, why, why_size)) return false;
        if (export_to_verify) {
            // The destination as the CPU left it, for the renderer to compare with its own.
            render_command &v = *export_to_verify;
            v.rare_to_set().export_expected.assign(port.ram + v.export_begin, port.ram + v.export_begin + v.export_bytes);
            commands.push_back(std::move(v));
            export_to_verify.reset();
            batch_resolves = true;
            jobs_unsettled = true;
            if (++resolves_held >= 8 || batch_full()) flush_batch(5);
        }
        const double export_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - export_from).count();
        if (export_log && export_logged < 3000) {
            ++export_logged;
            u64 bytes = 0;
            for (const auto &w : written) bytes += w.second;
            std::fprintf(stderr, "[xenos export] frame %llu vs %016llx: %llu vertices, %llu bytes in %zu ranges from %08x; released %.2f MB of kept "
                                 "resolves; settled pending jobs first: %s; %.2f ms in all, %.2f ms of it releasing; streams",
                         static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), static_cast<unsigned long long>(loaded[0]->hash),
                         static_cast<unsigned long long>(vertices), static_cast<unsigned long long>(bytes), written.size(),
                         written.empty() ? 0u : written[0].first, (kept_release_bytes.load(std::memory_order_relaxed) - released_before) / 1048576.0,
                         waited ? "yes" : "no", export_ms, touch_ms);
            u64 done_slots = 0;
            for (const auto &st : loaded[0]->program.steps) {
                if (st.what != UCODE::step::kind::vertex_fetch || (done_slots >> st.vfetch.slot & 1)) continue;
                done_slots |= 1ull << st.vfetch.slot;
                std::fprintf(stderr, " %u at %08x (%u words)", st.vfetch.slot, file[0x4800 + 2 * st.vfetch.slot] & ~3u,
                             (file[0x4800 + 2 * st.vfetch.slot + 1] >> 2) & 0xffffff);
            }
            std::fprintf(stderr, "; textures");
            u32 texture_slots = 0;
            for (const auto &st : loaded[0]->program.steps) {
                if (st.what != UCODE::step::kind::texture_fetch || (texture_slots >> st.tfetch.slot & 1)) continue;
                texture_slots |= 1u << st.tfetch.slot;
                const u32 *k = file.data() + 0x4800 + 6 * st.tfetch.slot;
                std::fprintf(stderr, " %u at %08x (format %u, %ux%u)", st.tfetch.slot, k[1] & ~0xfffu, k[1] & 0x3f, (k[2] & 0x1fff) + 1, ((k[2] >> 13) & 0x1fff) + 1);
            }
            std::fprintf(stderr, "\n");
        }
        for (const auto &[at, bytes] : written) jsm::g_ram_write_log.note(port.ram + at, bytes);
        if (!jsm::g_ram_write_log.active() && !written.empty()) textures.forget_reads();
        report_unmodelled("xenos CP", "a vertex shader's memory export: run on the CPU as its draw is taken from the ring, after the resolves before it (xenos_export.h)");
        if (draw_trace && tracing.load(std::memory_order_relaxed)) {
            u64 bytes = 0;
            for (const auto &w : written) bytes += w.second;
            std::fprintf(stderr, "[xenos draw] memory export: %llu vertices, %llu bytes in %zu ranges, the first at %08x\n",
                         static_cast<unsigned long long>(vertices), static_cast<unsigned long long>(bytes), written.size(),
                         written.empty() ? 0u : written[0].first);
        }
    }
    // XBOX360_VS_PROBE=hash[,n]: a draw whose vertex shader has that hash (the draw trace's "vs") run
    // on the CPU (xenos_export.cpp's interpreter) for its first n vertices (6), each one's position
    // export and where the viewport puts it: an implementation apart from the host shader's.
    // XBOX360_VS_PROBE=all[,n]: every draw, its first n vertices (64), a line each: how many land
    // inside the clip volume, behind the eye (w <= 0), not finite, and how many distinct positions
    // (geometry collapsed to a point shows as 1), with their box on screen, and a line for each
    // texture its pixel shader fetches (the fetch constant's fields).
    // XBOX360_VS_PROBE_FRAMES=a,b: only in frames a to b-1.
    // XBOX360_PS_LIST=hash (a debugging aid): the first draw with that pixel shader lists its parsed
    // steps (texture fetches, ALU ops by number with their operands, guards and predicates) and the
    // values of the constants they read, once.
    // XBOX360_VS_LIST=hash: the same for a vertex shader (its constants c0 on, not c256 on).
    // ",all" after the hash: every draw with it, not the first alone (its draw number given).
    for (u32 which = 0; which < 2; ++which) {
        static const char *const list_envs[2] = {test_env("XBOX360_VS_LIST"), test_env("XBOX360_PS_LIST")};
        const char *list_env = list_envs[which];
        if (!list_env || !loaded[which] || !loaded[which]->parsed) continue;
        const u64 want = std::strtoull(list_env, nullptr, 16);
        static bool listed_by[2] = {};
        bool &listed = listed_by[which];
        const bool every = std::strstr(list_env, ",all") != nullptr;
        if ((!listed || every) && loaded[which]->hash == want) {
            listed = true;
            if (every) std::fprintf(stderr, "[xenos ps list] -- draw %llu\n", static_cast<unsigned long long>(draws_done.load(std::memory_order_relaxed)));
            const auto &prog = loaded[which]->program;
            const u64 met = UCODE::guards_met(prog, std::span<const u32, UCODE::BOOL_COUNT>(file.data() + UCODE::BOOL_BASE, UCODE::BOOL_COUNT));
            std::fprintf(stderr, "[xenos ps list] %s %016llx: %zu steps, guards met %08x\n", which ? "ps" : "vs", static_cast<unsigned long long>(want), prog.steps.size(), met);
            const auto src = [&](const UCODE::alu::source &o) {
                char b[64];
                std::snprintf(b, sizeof b, "%s%s%c%u%s.%c%c%c%c%s", o.negate ? "-" : "", o.absolute ? "|" : "", o.temporary ? 'r' : 'c', o.index,
                              o.relative ? "[a0]" : o.loop_relative ? "[aL]" : "", "xyzw"[o.swizzle[0] & 3], "xyzw"[o.swizzle[1] & 3],
                              "xyzw"[o.swizzle[2] & 3], "xyzw"[o.swizzle[3] & 3], o.absolute ? "|" : "");
                return std::string(b);
            };
            std::vector<u32> consts;
            for (size_t i = 0; i < prog.steps.size(); ++i) {
                const auto &st = prog.steps[i];
                char head[64];
                std::snprintf(head, sizeof head, "  %3zu%s%s%s", i, st.guard >= 0 ? ((met >> st.guard) & 1 ? " [g+]" : " [g-]") : "",
                              st.predicated ? (st.condition ? " (p)" : " (!p)") : "", st.saved ? " (saved)" : "");
                if (st.what == UCODE::step::kind::vertex_fetch) {
                    const auto &v = st.vfetch;
                    const u32 *k = file.data() + render_command::FETCH_BASE + 2 * v.slot;
                    std::fprintf(stderr, "[xenos ps list] %s vfetch r%u.%c%c%c%c <- slot %u (r%u.%c) offset %u stride %u format %u%s%s exp %d; constant %08x %08x\n",
                                 head, v.dst_reg, "xyzw01?_"[v.dst_swizzle[0] & 7], "xyzw01?_"[v.dst_swizzle[1] & 7], "xyzw01?_"[v.dst_swizzle[2] & 7],
                                 "xyzw01?_"[v.dst_swizzle[3] & 7], v.slot, v.src_reg, "xyzw"[v.src_component & 3], v.offset, v.stride, v.format,
                                 v.is_signed ? " signed" : "", v.integer ? " integer" : "", v.exp_adjust, k[0], k[1]);
                    continue;
                }
                if (st.what == UCODE::step::kind::texture_fetch) {
                    std::fprintf(stderr, "[xenos ps list] %s tfetch r%u <- slot %u (r%u.%c%c%c) dim %u\n", head, st.tfetch.dst_reg, st.tfetch.slot,
                                 st.tfetch.src_reg, "xyzw"[st.tfetch.src_swizzle[0] & 3], "xyzw"[st.tfetch.src_swizzle[1] & 3],
                                 "xyzw"[st.tfetch.src_swizzle[2] & 3], st.tfetch.dimension);
                } else if (st.what == UCODE::step::kind::alu) {
                    const auto &a = st.op;
                    for (const auto *o : {&a.src[0], &a.src[1], &a.src[2], &a.scalar_a, &a.scalar_b})
                        if (!o->temporary && std::find(consts.begin(), consts.end(), o->index) == consts.end()) consts.push_back(o->index);
                    std::fprintf(stderr, "[xenos ps list] %s alu v%u -> %s%u mask %x (%s, %s, %s) | s%u -> %u mask %x (%s, %s)%s\n", head, a.vector_op,
                                 a.exporting ? "e" : "r", a.vector_dest, a.vector_mask, src(a.src[0]).c_str(), src(a.src[1]).c_str(), src(a.src[2]).c_str(),
                                 a.scalar_op, a.scalar_dest, a.scalar_mask, src(a.scalar_a).c_str(), src(a.scalar_b).c_str(), a.exporting ? " export" : "");
                } else {
                    std::fprintf(stderr, "[xenos ps list] %s kind %u\n", head, static_cast<u32>(st.what));
                }
            }
            std::sort(consts.begin(), consts.end());
            for (u32 n : consts) {
                const auto f = [&](u32 k) { return std::bit_cast<float>(file[0x4000 + 4 * ((which ? 256 : 0) + n) + k]); };
                std::fprintf(stderr, "[xenos ps list]   c%u = %.9g %.9g %.9g %.9g\n", n, f(0), f(1), f(2), f(3));
            }
        }
    }
    static const char *probe_env = test_env("XBOX360_VS_PROBE");
    static const auto probe_frames = [] {
        const char *e = test_env("XBOX360_VS_PROBE_FRAMES");
        std::pair<u64, u64> r{0, ~0ull};
        if (e) {
            char *comma{};
            r.first = std::strtoull(e, &comma, 0);
            if (comma && *comma == ',') r.second = std::strtoull(comma + 1, nullptr, 0);
        }
        return r;
    }();
    const u64 frame_now = frame.load(std::memory_order_relaxed);
    if (probe_env && loaded[0] && loaded[0]->parsed && frame_now >= probe_frames.first && frame_now < probe_frames.second) {
        char *end{};
        static const bool probe_all = std::strncmp(probe_env, "all", 3) == 0;
        static const u64 probe_hash = probe_all ? 0 : std::strtoull(probe_env, &end, 16);
        static const char *const probe_rest = probe_all ? probe_env + 3 : end;
        static const u32 probe_most = probe_rest && *probe_rest == ',' ? static_cast<u32>(std::strtoul(probe_rest + 1, nullptr, 0))
                                                                      : (probe_all ? 64u : 6u);
        if (probe_all || loaded[0]->hash == probe_hash) {
            export_run er;
            er.vs = &loaded[0]->program;
            er.met = UCODE::guards_met(loaded[0]->program, std::span<const u32, UCODE::BOOL_COUNT>(file.data() + UCODE::BOOL_BASE, UCODE::BOOL_COUNT));
            er.file = file.data();
            er.ram = port.ram;
            er.ram_size = port.ram_size;
            er.initiator = initiator;
            er.dma_base = dma_base;
            er.dma_size = dma_size;
            std::vector<std::array<float, 4>> positions, interps;
            er.probe = &positions;
            if (!probe_all) er.probe_interp = &interps;
            er.probe_most = probe_most;
            std::vector<std::pair<u32, u32>> written;
            u64 vertices = 0;
            char failed[240] = {};
            const bool ok = run_memory_exports(er, written, vertices, failed, sizeof failed);
            const auto f = [&](u32 reg) { return std::bit_cast<float>(file[reg]); };
            if (probe_all) {
                // Divided by w where the VTE says the position is homogeneous (VTX_XY_FMT clear).
                const bool divide = !(file[CTX::PA_CL_VTE_CNTL] & 0x100);
                u32 inside = 0, behind = 0, odd = 0;
                float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, z0 = 1e30f, z1 = -1e30f;
                std::vector<std::array<u32, 4>> seen;
                for (const auto &p : positions) {
                    if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]) || !std::isfinite(p[3])) {
                        ++odd;
                        continue;
                    }
                    const std::array<u32, 4> key{std::bit_cast<u32>(p[0]), std::bit_cast<u32>(p[1]), std::bit_cast<u32>(p[2]), std::bit_cast<u32>(p[3])};
                    if (std::find(seen.begin(), seen.end(), key) == seen.end()) seen.push_back(key);
                    if (divide && p[3] <= 0.0f) {
                        ++behind;
                        continue;
                    }
                    const float w = divide ? p[3] : 1.0f;
                    if (std::fabs(p[0]) <= w && std::fabs(p[1]) <= w && p[2] >= 0.0f && p[2] <= w) ++inside;
                    const float sx = p[0] / w * f(CTX::PA_CL_VPORT_XSCALE) + f(CTX::PA_CL_VPORT_XSCALE + 1);
                    const float sy = p[1] / w * f(CTX::PA_CL_VPORT_XSCALE + 2) + f(CTX::PA_CL_VPORT_XSCALE + 3);
                    x0 = std::min(x0, sx), x1 = std::max(x1, sx), y0 = std::min(y0, sy), y1 = std::max(y1, sy);
                    z0 = std::min(z0, p[2] / w), z1 = std::max(z1, p[2] / w);
                }
                std::fprintf(stderr, "[xenos probe all] frame %llu draw %llu vs %016llx ps %016llx prim %u indices %u vte %08x colormask %08x depthcontrol %08x "
                             "surface %08x color0 %08x depth %08x blend0 %08x mode %08x program %08x su %08x: %s %zu sampled, "
                             "%u inside, %u behind, %u not finite, %zu distinct; screen x %g..%g y %g..%g; z %g..%g (of 0..1; its viewport's %g + %g), clip %08x; "
                             "indices at %08x size %08x hash %016llx, positions' hash %016llx%s\n",
                             static_cast<unsigned long long>(frame_now),
                             static_cast<unsigned long long>(draws_done.load(std::memory_order_relaxed)), static_cast<unsigned long long>(loaded[0]->hash),
                             static_cast<unsigned long long>(loaded[1] ? loaded[1]->hash : 0),
                             initiator & 0x3f, initiator >> 16, file[CTX::PA_CL_VTE_CNTL], file[CTX::RB_COLOR_MASK], file[CTX::RB_DEPTHCONTROL],
                             file[CTX::RB_SURFACE_INFO], file[CTX::color_info(0)], file[CTX::RB_DEPTH_INFO], file[CTX::RB_BLENDCONTROL0], file[CTX::RB_MODECONTROL],
                             file[CTX::SQ_PROGRAM_CNTL], file[CTX::PA_SU_SC_MODE_CNTL],
                             ok ? "ran," : failed, positions.size(), inside, behind, odd, seen.size(), x0, x1, y0, y1, z0, z1,
                             f(CTX::PA_CL_VPORT_XSCALE + 5), f(CTX::PA_CL_VPORT_XSCALE + 4), file[0x2204], dma_base, dma_size,
                             static_cast<unsigned long long>([&]() -> u64 {
                                 const u64 bytes = (initiator >> 16) * (((initiator >> 11) & 1) ? 4ull : 2ull), at = dma_base & ~1u;
                                 return ((initiator >> 6) & 3) == 0 && at + bytes <= port.ram_size ? XXH3_64bits(port.ram + at, bytes) : 0;
                             }()),
                             static_cast<unsigned long long>(XXH3_64bits(positions.data(), positions.size() * sizeof positions[0])),
                             loaded[1] && loaded[1]->parsed && loaded[1]->program.exports_depth ? "; the pixel shader exports depth" : "");
                // The pixel shader's textures: each fetch constant once (Xenia's field notes:
                // dword 0 signs 2-9, clamps 10-18; 1 format 0-5, address 12-31; 2 size; 3 exp_adjust
                // 13-18, filters mag 19-20, min 21-22, mip 23-24, aniso 25-27; 4 mip levels 2-9,
                // LOD bias 12-21; 5 dimension 9-10, packed mips 11, mip address 12-31).
                if (loaded[1] && loaded[1]->parsed) {
                    u32 done_slots = 0;
                    for (const auto &st : loaded[1]->program.steps) {
                        if (st.what != UCODE::step::kind::texture_fetch || (done_slots >> st.tfetch.slot & 1)) continue;
                        done_slots |= 1u << st.tfetch.slot;
                        const u32 *c = file.data() + 0x4800 + 6 * st.tfetch.slot;
                        const u32 dim = (c[5] >> 9) & 3;
                        const u32 w = dim == 0 ? (c[2] & 0xffffff) + 1 : (c[2] & 0x1fff) + 1, h = dim == 0 ? 1 : ((c[2] >> 13) & 0x1fff) + 1;
                        std::fprintf(stderr, "[xenos probe tex] draw %llu ps %016llx slot %u fetch-dim %u: format %u %ux%u dim %u tiled %u at %08x, "
                                     "signs %u%u%u%u exp %d, mag %u min %u mip %u aniso %u, levels %u-%u packed %u mips at %08x, "
                                     "bias %d, clamp %u/%u, swizzle %03x\n",
                                     static_cast<unsigned long long>(draws_done.load(std::memory_order_relaxed)),
                                     static_cast<unsigned long long>(loaded[1]->hash), st.tfetch.slot, st.tfetch.dimension, c[1] & 0x3f, w, h, dim,
                                     c[0] >> 31, c[1] & ~0xfffu, (c[0] >> 2) & 3, (c[0] >> 4) & 3, (c[0] >> 6) & 3, (c[0] >> 8) & 3,
                                     static_cast<int>(static_cast<i32>(c[3] << 13) >> 26), (c[3] >> 19) & 3, (c[3] >> 21) & 3, (c[3] >> 23) & 3,
                                     (c[3] >> 25) & 7, (c[4] >> 2) & 0xf, (c[4] >> 6) & 0xf, (c[5] >> 11) & 1, c[5] & ~0xfffu,
                                     static_cast<int>(static_cast<i32>(c[4] << 10) >> 22), (c[0] >> 10) & 7, (c[0] >> 13) & 7, (c[3] >> 1) & 0xfff);
                    }
                }
            } else {
            // Its vertex fetches' streams: each slot once, its address and size (the fetch constant's
            // dwords 0 and 1: address bits 2-31, words 2-25).
            std::string streams;
            if (loaded[0] && loaded[0]->parsed) {
                u64 done_slots = 0;
                for (const auto &st : loaded[0]->program.steps) {
                    if (st.what != UCODE::step::kind::vertex_fetch || (done_slots >> st.vfetch.slot & 1)) continue;
                    done_slots |= 1ull << st.vfetch.slot;
                    char part[64];
                    std::snprintf(part, sizeof part, " slot %u at %08x (%u words)", st.vfetch.slot, file[0x4800 + 2 * st.vfetch.slot] & ~3u,
                                  (file[0x4800 + 2 * st.vfetch.slot + 1] >> 2) & 0xffffff);
                    streams += part;
                }
            }
            std::fprintf(stderr, "[xenos probe] frame %llu vs %016llx, %u indices: %s; viewport x %g %g y %g %g z %g %g, vte %08x; streams%s\n",
                         static_cast<unsigned long long>(frame_now), static_cast<unsigned long long>(probe_hash), initiator >> 16, ok ? "ran" : failed, f(CTX::PA_CL_VPORT_XSCALE),
                         f(CTX::PA_CL_VPORT_XSCALE + 1), f(CTX::PA_CL_VPORT_XSCALE + 2), f(CTX::PA_CL_VPORT_XSCALE + 3),
                         f(CTX::PA_CL_VPORT_XSCALE + 4), f(CTX::PA_CL_VPORT_XSCALE + 5), file[CTX::PA_CL_VTE_CNTL], streams.c_str());
            // XBOX360_VS_PROBE_CONSTANTS=n: its first n vertex shader constants too.
            static const long probe_constants = test_env("XBOX360_VS_PROBE_CONSTANTS") ? std::atol(test_env("XBOX360_VS_PROBE_CONSTANTS")) : 0;
            for (long k = 0; k < std::min<long>(probe_constants, 256); ++k)
                std::fprintf(stderr, "[xenos probe]   c%ld %g %g %g %g\n", k, std::bit_cast<float>(file[0x4000 + 4 * k]), std::bit_cast<float>(file[0x4000 + 4 * k + 1]),
                             std::bit_cast<float>(file[0x4000 + 4 * k + 2]), std::bit_cast<float>(file[0x4000 + 4 * k + 3]));
            for (const auto &p : positions) {
                const float w = p[3] != 0.0f ? p[3] : 1.0f;
                std::fprintf(stderr, "[xenos probe]   position %g %g %g %g: screen %g %g depth %g\n", p[0], p[1], p[2], p[3],
                             p[0] / w * f(CTX::PA_CL_VPORT_XSCALE) + f(CTX::PA_CL_VPORT_XSCALE + 1),
                             p[1] / w * f(CTX::PA_CL_VPORT_XSCALE + 2) + f(CTX::PA_CL_VPORT_XSCALE + 3),
                             p[2] / w * f(CTX::PA_CL_VPORT_XSCALE + 4) + f(CTX::PA_CL_VPORT_XSCALE + 5));
            }
            for (const auto &q : interps) std::fprintf(stderr, "[xenos probe]   interpolator 0: %g %g %g %g\n", q[0], q[1], q[2], q[3]);
            }
        }
    }
    render_command &c = commands.next_place(); // pushed at the end where it is recorded; captured into again where not
    bool recorded = false;
    const u64 t0 = CAPTURE_TIMES ? emu_rdtsc() : 0;
    // The draw that stops the machine: its shaders' words, the boolean constants and the texture
    // fetch constants its shaders read, to read what it asked for.
    const auto stopping = [&] {
        for (u32 n = 0; n < 2; ++n) {
            const auto &s = loaded[n];
            if (!s) continue;
            std::fprintf(stderr, "[xenos draw] the stopping draw's %s shader (%zu words, %zu steps, %zu guards):", n ? "pixel" : "vertex",
                         s->words.size(), s->program.steps.size(), s->program.guards.size());
            for (size_t i = 0; i < s->words.size(); ++i) std::fprintf(stderr, "%s%08x", i % 12 ? " " : "\n[xenos draw]   ", s->words[i]);
            std::fprintf(stderr, "\n");
            for (const auto &st : s->program.steps) {
                if (st.what != UCODE::step::kind::texture_fetch) continue;
                const u32 *k = &file[render_command::FETCH_BASE + 6 * st.tfetch.slot];
                std::fprintf(stderr, "[xenos draw]   %s texture fetch slot %u (dimension %u): %08x %08x %08x %08x %08x %08x\n", n ? "pixel" : "vertex",
                             st.tfetch.slot, st.tfetch.dimension, k[0], k[1], k[2], k[3], k[4], k[5]);
            }
        }
        const auto f = [&](u32 index) { return file[index]; };
        std::fprintf(stderr, "[xenos draw]   mode %08x surface %08x colour %08x %08x %08x %08x depth %08x mask %08x depthcontrol %08x blend %08x %08x %08x %08x copy %08x %08x\n",
                     f(CTX::RB_MODECONTROL), f(CTX::RB_SURFACE_INFO), f(CTX::color_info(0)), f(CTX::color_info(1)), f(CTX::color_info(2)),
                     f(CTX::color_info(3)), f(CTX::RB_DEPTH_INFO), f(CTX::RB_COLOR_MASK), f(CTX::RB_DEPTHCONTROL), f(CTX::blend_control(0)),
                     f(CTX::blend_control(1)), f(CTX::blend_control(2)), f(CTX::blend_control(3)), f(CTX::RB_COPY_CONTROL), f(CTX::RB_COPY_DEST_INFO));
        std::fprintf(stderr, "[xenos draw]   booleans");
        for (u32 i = 0; i < UCODE::BOOL_COUNT; ++i) std::fprintf(stderr, " %08x", file[UCODE::BOOL_BASE + i]);
        std::fprintf(stderr, "\n");
        return false;
    };
    // Pending resolves whose bytes the renderer has put in RAM since: pending no more.
    if (!pending.empty() && renderer.retired_serial) {
        const u64 retired = renderer.retired_serial(renderer.context);
        // (One kept on the GPU stays: its bytes are not in RAM.) Walked only where one has retired: every draw had
        // walked the whole list, 6.5% of the command processor's thread in Red Dead's town.
        if (pending.least_unkept_serial() <= retired)
            pending.erase_if([&](const pending_surface &p) { return p.serial && p.serial <= retired && !p.kept; });
        retired_seen = std::max(retired_seen, retired);
        constants_landed(retired);
    }
    if (keep_over_budget) {
        // Kept past their budget: all into RAM, the copies let go.
        keep_over_budget = false;
        if (!release_kept(0, ~0u, why, why_size, 3)) return stopping();
    }
    // (A resolve captured below is kept where these hold and it is a copy into the renderer's memory: c.keep.)
    resolves_will_be_kept(keep_resolves && !keep_paused && async_resolves.load(std::memory_order_relaxed) && port.keep_pages != nullptr);
    texture_census_now.store(census_on(frame.load(std::memory_order_relaxed)), std::memory_order_relaxed);
    c.strip_wanted = 0;
    if (!capture(file.data(), port.ram, port.ram_size, loaded[0], loaded[1], initiator, dma_base, dma_size, c, recorded, why,
                 why_size, &pending, &textures))
        return stopping();
    if (c.strip_wanted && strips_wanted.size() < 1024) strips_wanted.insert(c.strip_wanted - 1);
    if constexpr (CAPTURE_TIMES) {
        capture_ticks.fetch_add(emu_rdtsc() - t0, std::memory_order_relaxed);
        u64 bytes = 0;
        for (const auto &m : c.memory) bytes += m.bytes.size();
        capture_bytes.fetch_add(bytes, std::memory_order_relaxed);
        for (u32 k = 0; k < 8; ++k) capture_part_ticks[k].fetch_add(c.capture_parts[k], std::memory_order_relaxed);
    }
    if (c.needs_settle) {
        // It reads a pending resolve's bytes: once they are in RAM, recorded again.
        if (!jsm::g_ram_write_log.active()) textures.forget_reads(); // what the resolves wrote is in RAM now (noted where logged)
        textures.take_back(); // this capture's copies are not sent
        if (keep_resolves) {
            // Kept resolves stay pending: the ones it reaches into RAM (with any not kept waited
            // for), and recorded again against the rest; a few rounds, then all of them.
            for (u32 round = 0; c.needs_settle; ++round) {
                const u32 b = round < 8 ? c.needs_settle_begin : 0, e = round < 8 ? c.needs_settle_end : ~0u;
                // XBOX360_KEPT_CENSUS=1: each kind of read that released kept resolves, at its 1st,
                // 100th and 10,000th time.
                static const bool census = test_env("XBOX360_KEPT_CENSUS") != nullptr;
                if (census) {
                    static std::map<std::string, u64> seen;
                    // Kinds by the reason's words before its details (the first's details printed).
                    const std::string why_text(c.needs_settle_why);
                    const std::string why_kind = why_text.substr(0, why_text.find(" ("));
                    const u64 n = ++seen[why_kind];
                    if (n == 1 || n == 100 || n == 10000)
                        std::fprintf(stderr, "[xenos kept] %llu: %s (%08x-%08x)\n", static_cast<unsigned long long>(n), n == 1 ? why_text.c_str() : why_kind.c_str(), b, e);
                    // Each draw's read of a vertex buffer there (the first 400): the CPU wrote that buffer before the
                    // resolve was recorded (a later write of its would have put the resolve into RAM first).
                    static u32 buffers = 0;
                    if (why_text.starts_with("a vertex buffer") && ++buffers <= 400) {
                        std::fprintf(stderr, "[xenos kept] frame %llu: a vertex buffer %08x-%08x, its draw after the resolves over it:",
                                     static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), b, e);
                        for (const auto &p : pending)
                            if (p.begin < e && p.end > b)
                                std::fprintf(stderr, " %08x-%08x (frame %llu, serial %llu%s)", p.begin, p.end, static_cast<unsigned long long>(p.frame),
                                             static_cast<unsigned long long>(p.serial), p.kept ? ", kept" : "");
                        std::fprintf(stderr, "\n");
                    }
                }
                if (!release_kept(b & ~0xfffu, e > ~0xfffu ? ~0u : (e + 0xfff) & ~0xfffu, why, why_size, 1)) return false;
                bool unkept = false;
                for (const auto &p : pending) unkept |= !p.kept && (round >= 8 || (p.begin < e && p.end > b));
                // (A texture made by memory exports: theirs kept on the GPU from now on.)
                if (unkept && std::string_view(c.needs_settle_why).starts_with("a texture"))
                    for (const auto &p : pending)
                        if (p.exported && p.begin < e && p.end > b && std::ranges::find(exports_sampled, p.exporter, &sampled_export::hash) == exports_sampled.end())
                            exports_sampled.push_back({p.exporter});
                if (unkept && !settle_pending(c.needs_settle_why, why, why_size)) return false;
                if (!jsm::g_ram_write_log.active()) textures.forget_reads();
                if (!capture(file.data(), port.ram, port.ram_size, loaded[0], loaded[1], initiator, dma_base, dma_size, c, recorded,
                             why, why_size, round < 8 ? &pending : nullptr, &textures))
                    return stopping();
                if (c.needs_settle) textures.take_back();
                if (round >= 8) break;
            }
        } else {
            if (!settle_pending(c.needs_settle_why, why, why_size)) return false;
            if (!capture(file.data(), port.ram, port.ram_size, loaded[0], loaded[1], initiator, dma_base, dma_size, c, recorded,
                         why, why_size, nullptr, &textures))
                return stopping();
        }
    }
    // XBOX360_DUMP_VS=hash,hash,... (with XBOX360_TARGET_DUMP=folder for the files, from frame
    // XBOX360_DUMP_FROM on): the targets the first draw with each of those vertex shaders sees
    // (the draw trace's "vs"), read back before it draws, as d<800000+k>.
    if (recorded && c.what == render_command::kind::draw && c.vs) {
        static std::vector<u64> dump_vs = [] {
            std::vector<u64> v;
            for (const char *e = test_env("XBOX360_DUMP_VS"); e && *e;) {
                v.push_back(std::strtoull(e, nullptr, 16));
                e = std::strchr(e, ',');
                if (e) ++e;
            }
            return v;
        }();
        static const u64 dump_from = test_env("XBOX360_DUMP_FROM") ? std::strtoull(test_env("XBOX360_DUMP_FROM"), nullptr, 0) : 0;
        static u32 dumped_vs = 0;
        if (!dump_vs.empty() && frame.load(std::memory_order_relaxed) >= dump_from)
            if (const auto hit = std::find(dump_vs.begin(), dump_vs.end(), c.vs->hash); hit != dump_vs.end()) {
                dump_vs.erase(hit);
                c.dump = 800000 + ++dumped_vs;
                std::fprintf(stderr, "[xenos cp] frame %llu: the draw with vs %016llx dumped as d%u\n",
                             static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), static_cast<unsigned long long>(c.vs->hash), c.dump - 1);
            }
    }
    // Inside an occlusion query (zpd_open): a draw counted, up to ZPD_DRAWS since the query's write.
    // A draw that tests and writes nothing is not recorded: its samples (all pass) are not counted.
    if (renderer.counts_samples && !(recorded && c.what == render_command::kind::resolve) && ((file[CTX::RB_MODECONTROL] & 7) == 4 || (file[CTX::RB_MODECONTROL] & 7) == 5)) {
        if (recorded && zpd_open && zpd_draws < ZPD_DRAWS) {
            c.count = true;
            ++zpd_draws;
            // XBOX360_ZPD_DUMP=frame[,n] (with XBOX360_TARGET_DUMP=folder for the files): the depth
            // and stencil the first n counted draws from that frame on test against (1 if n is not
            // given), as the renderer's d<900000+k> files.
            static long zpd_dumps = [] {
                const char *e = test_env("XBOX360_ZPD_DUMP");
                const char *comma = e ? std::strchr(e, ',') : nullptr;
                return e ? (comma ? std::atol(comma + 1) : 1L) : 0L;
            }();
            static const u64 zpd_dump_from = test_env("XBOX360_ZPD_DUMP") ? std::strtoull(test_env("XBOX360_ZPD_DUMP"), nullptr, 0) : 0;
            static u32 zpd_dumped = 0;
            if (zpd_dumps > 0 && frame.load(std::memory_order_relaxed) >= zpd_dump_from && c.what == render_command::kind::draw) {
                --zpd_dumps;
                c.dump = 900000 + ++zpd_dumped;
                std::fprintf(stderr, "[xenos zpd] frame %llu: counted draw dumped as d%u\n", static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)),
                             c.dump - 1);
            }
        } else {
            if (zpd_open && !recorded)
                report_unmodelled("xenos CP", "a draw that tests and writes nothing inside an occlusion query: not drawn, its samples not counted (the query ends visible)");
            if (zpd_open && recorded) zpd_open = false; // past ZPD_DRAWS: the query ends visible
            zpd_missed = true;
        }
    }
    if (recorded && c.what == render_command::kind::resolve) {
        if (c.copy && !c.memory.empty()) last_resolve = {c.memory[0].address, c.dest_extent};
        resolves_done.fetch_add(1, std::memory_order_relaxed);
        if ((c.reg(CTX::RB_COPY_DEST_BASE) & 0x1ffff000u) == front_address.load(std::memory_order_relaxed))
            front_resolves.fetch_add(1, std::memory_order_relaxed);
    } else if (recorded) {
        draws_done.fetch_add(1, std::memory_order_relaxed);
    }
    const bool trace_now = tracing.load(std::memory_order_relaxed);
    if (draw_trace && trace_now && (!recorded || c.what == render_command::kind::draw)) {
        const u32 *f = file.data();
        auto r = [&](u32 index) { return f[index]; };
        const u32 offset = r(CTX::PA_SC_WINDOW_OFFSET), tl = r(CTX::PA_SC_WINDOW_SCISSOR_TL), br = r(CTX::PA_SC_WINDOW_SCISSOR_BR);
        std::fprintf(stderr,
                     "[xenos draw] %s: initiator %08x mode %08x depthcontrol %08x colormask %08x surface %08x color %08x depth "
                     "%08x, window offset (%d,%d) scissor (%u,%u)-(%u,%u) screen scissor %08x %08x, vte %08x vport y %g %g, "
                     "bins mask %016llx select %016llx, depth clear %08x, blend %08x colorcontrol %08x\n",
                     recorded ? "drawn" : "no effect", initiator, r(CTX::RB_MODECONTROL), r(CTX::RB_DEPTHCONTROL),
                     r(CTX::RB_COLOR_MASK), r(CTX::RB_SURFACE_INFO), r(CTX::RB_COLOR_INFO), r(CTX::RB_DEPTH_INFO),
                     static_cast<i32>(offset << 17) >> 17, static_cast<i32>(offset << 1) >> 17, tl & 0x7fff, (tl >> 16) & 0x7fff,
                     br & 0x7fff, (br >> 16) & 0x7fff, r(0x200e), r(0x200f), r(CTX::PA_CL_VTE_CNTL),
                     std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE + 2)), std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE + 3)),
                     static_cast<unsigned long long>(bin_mask), static_cast<unsigned long long>(bin_select), r(CTX::RB_DEPTH_CLEAR),
                     r(CTX::RB_BLENDCONTROL0), r(CTX::RB_COLORCONTROL));
        if (recorded) {
            // Its size, shaders, the viewport's x and z, clipping and culling, and its textures.
            std::fprintf(stderr,
                         "[xenos draw]   %u indices, primitive %u%s, vs %016llx ps %016llx, vport x %g %g z %g %g, clip %08x mode %08x",
                         initiator >> 16, initiator & 0x3f, c.indices >= 0 ? " indexed" : "",
                         static_cast<unsigned long long>(c.vs->hash), static_cast<unsigned long long>(c.ps->hash),
                         std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE)), std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE + 1)),
                         std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE + 4)), std::bit_cast<float>(r(CTX::PA_CL_VPORT_XSCALE + 5)),
                         r(CTX::PA_CL_CLIP_CNTL), r(CTX::PA_SU_SC_MODE_CNTL));
            // Every texture it samples: copied now, or already kept by the renderer ("kept");
            // the fetch constant's swizzle (dword 3 bits 1-12, three bits a component), and a
            // copy's byte range (least-greatest).
            for (u32 slot = 0; slot < c.textures.size(); ++slot) {
                if (c.texture_links[slot]) std::fprintf(stderr, "; t%u the picture of the resolve at %08x", slot, c.texture_links[slot] - 1);
                if (c.textures[slot] < 0 && !c.texture_keys[slot]) continue;
                const u32 *t = &c.fetch[6 * slot];
                const u32 dim = (t[5] >> 9) & 3, sw = (t[3] >> 1) & 0xfff;
                std::fprintf(stderr, "; t%u format %u dim %u %ux%u at %08x pitch %u%s signs %02x swizzle %o%o%o%o", slot, t[1] & 0x3f, dim,
                             dim == 2 ? (t[2] & 0x7ff) + 1 : (t[2] & 0x1fff) + 1,
                             dim == 2 ? ((t[2] >> 11) & 0x7ff) + 1 : ((t[2] >> 13) & 0x1fff) + 1, t[1] & ~0xfffu,
                             ((t[0] >> 22) & 0x1ff) * 32, (t[0] >> 31) ? " tiled" : "", (t[0] >> 2) & 0xff, sw & 7, (sw >> 3) & 7,
                             (sw >> 6) & 7, (sw >> 9) & 7);
                if (c.textures[slot] < 0) {
                    // Kept: an 8-bit linear texture's bytes read from RAM as they are now.
                    std::fprintf(stderr, " kept");
                    const u32 height = dim == 2 ? ((t[2] >> 11) & 0x7ff) + 1 : ((t[2] >> 13) & 0x1fff) + 1;
                    const u32 bytes = ((t[0] >> 22) & 0x1ff) * 32 * height;
                    if ((t[1] & 0x3f) == 2 && !(t[0] >> 31) && bytes <= (1u << 22)) {
                        // Its picture's bytes only (the rows' first `width`), not the pitch's padding.
                        const u32 width = dim == 2 ? (t[2] & 0x7ff) + 1 : (t[2] & 0x1fff) + 1, pitch = ((t[0] >> 22) & 0x1ff) * 32;
                        u8 lo = 255, hi = 0;
                        u64 sum = 0, zeros = 0;
                        char ignored[8];
                        for (u32 y = 0; y < height; ++y)
                            for (u32 x = 0; x < width; x += 4) {
                                u32 v = 0;
                                if (!ram_read((t[1] & ~0xfffu) + y * pitch + x, v, ignored, sizeof ignored)) break;
                                for (u32 k = 0; k < 4; ++k) {
                                    const u8 b = static_cast<u8>(v >> (8 * k));
                                    lo = std::min(lo, b), hi = std::max(hi, b), sum += b, zeros += b == 0;
                                }
                            }
                        std::fprintf(stderr, " picture %u-%u mean %.1f zeros %llu of %u", lo, hi, double(sum) / (width * height), static_cast<unsigned long long>(zeros),
                                     width * height);
                    }
                    continue;
                }
                const auto &bytes = c.memory[static_cast<size_t>(c.textures[slot])].bytes;
                u8 lo = 255, hi = 0;
                for (u8 b : bytes) lo = std::min(lo, b), hi = std::max(hi, b);
                std::fprintf(stderr, " bytes %zu %u-%u", bytes.size(), lo, hi);
            }
            std::fprintf(stderr, "\n");
            // The vertex shader's fetches: slot, dword offset and stride, format (Xenia's
            // numbering), signed/integer/exponent, the fetch constant's endian and the register.
            std::fprintf(stderr, "[xenos draw]   vfetch");
            for (const auto &st : c.vs->program.steps) {
                if (st.what != UCODE::step::kind::vertex_fetch) continue;
                const auto &f = st.vfetch;
                const u32 *k = &c.fetch[2 * f.slot];
                std::fprintf(stderr, " [s%u +%u /%u f%u%s%s e%d end%u r%u]", f.slot, f.offset, f.stride, f.format, f.is_signed ? " s" : "",
                             f.integer ? " i" : "", f.exp_adjust, k[1] & 3, f.dst_reg);
            }
            std::fprintf(stderr, "\n");
        }
    }
    if (draw_trace && trace_now && recorded && c.what == render_command::kind::draw && (initiator >> 16) <= 8) {
        // A small draw's first vertex buffer, as big-endian floats.
        for (u32 slot = 0; slot < c.vertices.size(); ++slot) {
            if (c.vertices[slot] < 0) continue;
            const memory_copy &m = c.memory[static_cast<size_t>(c.vertices[slot])];
            std::fprintf(stderr, "[xenos draw]   vertex slot %u at %08x:", slot, m.address);
            for (size_t i = 0; i + 4 <= m.bytes.size() && i < 4 * 24; i += 4) {
                const u32 v = (u32(m.bytes[i]) << 24) | (u32(m.bytes[i + 1]) << 16) | (u32(m.bytes[i + 2]) << 8) | m.bytes[i + 3];
                std::fprintf(stderr, " %g", std::bit_cast<float>(v));
            }
            std::fprintf(stderr, "\n");
            break;
        }
    }
    if (!recorded) return true;
    const bool resolve = c.what == render_command::kind::resolve;
    const u64 census_frame = frame.load(std::memory_order_relaxed);
    const bool census_now = census_on(census_frame);
    if (census_at && census_now) {
        static u64 line_frame = 0;
        if (census_frame != line_frame && !census_tokens.empty()) {
            // Runs of a token as token*n.
            std::string line;
            for (size_t i = 0; i < census_tokens.size();) {
                size_t j = i;
                while (j < census_tokens.size() && census_tokens[j] == census_tokens[i]) ++j;
                line += " " + census_tokens[i] + (j - i > 1 ? "*" + std::to_string(j - i) : "");
                i = j;
            }
            std::fprintf(stderr, "[xenos resolve census] frame %llu:%s\n", static_cast<unsigned long long>(line_frame), line.c_str());
            census_tokens.clear();
        }
        line_frame = census_frame;
        if (resolve && census_at == ~0u && c.copy) {
            census_dests.insert(c.reg(CTX::RB_COPY_DEST_BASE));
            char token[64];
            std::snprintf(token, sizeof token, "R%x(%ux%u)", c.reg(CTX::RB_COPY_DEST_BASE) >> 12, c.rect_w, c.rect_h);
            census_tokens.emplace_back(token);
        } else if (resolve && c.reg(CTX::RB_COPY_DEST_BASE) == census_at)
            census_tokens.emplace_back(c.rect_w == 640 && c.rect_h == 360 ? (c.clear_color ? "Qc" : "Q") : "F" + std::to_string(c.rect_w));
    }
    if (resolve && census_now && !census_at) {
        const u32 offset = c.reg(CTX::PA_SC_WINDOW_OFFSET), info = c.reg(CTX::RB_COPY_DEST_INFO);
        std::fprintf(stderr,
                     "[xenos resolve census] frame %llu: rect (%u,%u) %ux%u window (%d,%d) dest %08x pitch %08x format %u number %u endian %u "
                     "bias %d copy %d clear %d%d; surface %08x color %08x (format %u) depth %08x control %08x\n",
                     static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), c.rect_x, c.rect_y, c.rect_w, c.rect_h,
                     static_cast<i32>(offset << 17) >> 17, static_cast<i32>(offset << 1) >> 17, c.reg(CTX::RB_COPY_DEST_BASE),
                     c.reg(CTX::RB_COPY_DEST_PITCH), (info >> 7) & 0x3f, (info >> 13) & 7, info & 7, static_cast<i32>(info << 10) >> 26,
                     c.copy, c.clear_color, c.clear_depth, c.reg(CTX::RB_SURFACE_INFO), c.reg(CTX::color_info(c.resolve_source())),
                     (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf, c.reg(CTX::RB_DEPTH_INFO), c.reg(CTX::RB_COPY_CONTROL));
    }
    if (resolve_trace && trace_now) {
        if (resolve) {
            const u32 offset = c.reg(CTX::PA_SC_WINDOW_OFFSET);
            std::fprintf(stderr, "[xenos resolve] %.3f ms ", trace_ms());
            std::fprintf(stderr,
                         "[xenos resolve] control %08x rect (%u,%u) %ux%u, window offset (%d,%d), dest %08x pitch %08x, copy %d clear %d%d; "
                         "draws %u, skipped by bins %u, bins select %016llx; surface %08x color %08x depth %08x dest info %08x clear colour %08x\n",
                         c.reg(CTX::RB_COPY_CONTROL), c.rect_x, c.rect_y, c.rect_w, c.rect_h, static_cast<i32>(offset << 17) >> 17, static_cast<i32>(offset << 1) >> 17,
                         c.reg(CTX::RB_COPY_DEST_BASE), c.reg(CTX::RB_COPY_DEST_PITCH), c.copy, c.clear_color, c.clear_depth, draws_since,
                         skipped_since, static_cast<unsigned long long>(bin_select), c.reg(CTX::RB_SURFACE_INFO), c.reg(CTX::RB_COLOR_INFO),
                         c.reg(CTX::RB_DEPTH_INFO), c.reg(CTX::RB_COPY_DEST_INFO), c.reg(CTX::RB_COLOR_CLEAR));
            draws_since = skipped_since = 0;
        } else {
            ++draws_since;
        }
    }
    c.traced = (resolve_trace || draw_trace) && trace_now;
    c.retired_seen = retired_seen;
    if (constants_coming && c.what == render_command::kind::draw) note_constant_reads(c);
    // Textures the index dropped ride with this command; a resolve may write what this run
    // hashed.
    if (!textures.dropped.empty()) c.rare_to_set().drop_textures = std::move(textures.dropped), textures.dropped.clear();
    if (!textures.buffers_dropped.empty()) c.rare_to_set().drop_buffers = std::move(textures.buffers_dropped), textures.buffers_dropped.clear();
    if (resolve && !jsm::g_ram_write_log.active()) textures.forget_reads();
    if (resolve && async_resolves.load(std::memory_order_relaxed)) {
        // Handed over, not waited for: its destination pending until it retires or the next wait.
        c.serial = ++resolve_serial;
        c.recorded_tick = store_check_tick();
        c.keep = keep_resolves && !keep_paused && c.gpu_memory && c.copy && !c.memory.empty();
        pending_surface p;
        strip_place strip;
        p.serial = c.serial;
        p.frame = frame.load(std::memory_order_relaxed);
        p.gpu = c.gpu_memory;
        p.kept = c.keep;
        const bool chained = c.chain;
        if (c.copy && !c.memory.empty()) {
            p.begin = c.memory[0].address;
            p.end = p.begin + c.dest_extent;
            p.pitch = c.reg(CTX::RB_COPY_DEST_PITCH) & 0x3fff;
            p.height = (c.reg(CTX::RB_COPY_DEST_PITCH) >> 16) & 0x3fff;
            p.rect_x = c.rect_x;
            p.rect_y = c.rect_y;
            p.rect_w = c.rect_w;
            p.rect_h = c.rect_h;
            p.endian = c.reg(CTX::RB_COPY_DEST_INFO) & 7;
            p.picture = c.keep_picture;
            p.is_float = !c.depth_resolve() && ((c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf) == 0xe;
            p.depth = !c.depth_resolve() ? 0 : ((c.reg(CTX::RB_DEPTH_INFO) >> 16) & 1) ? 2 : 1;
            p.swap = (c.reg(CTX::RB_COPY_DEST_INFO) >> 24) & 1;
            const u32 from = c.depth_resolve() ? 0 : (c.reg(CTX::color_info(c.resolve_source())) >> 16) & 0xf;
            p.source = static_cast<u8>(from == 1 ? 0 : from);
            // XBOX360_STRIP_PICTURES=0 (a test's): each resolve a surface of its own.
            static const bool strips = !(test_env("XBOX360_STRIP_PICTURES") && test_env("XBOX360_STRIP_PICTURES")[0] == '0');
            if (strips && !(c.reg(CTX::RB_COPY_DEST_INFO) & 8)) strip = place_strip(pending.all(), p);
            c.strip_of = strip.of, c.strip_x = strip.x, c.strip_y = strip.y;
            // (A count of entries, not of releases: one colour table's 32 slices pass it at once.)
            static const bool early = !(test_env("XBOX360_EARLY_ENCODE") && test_env("XBOX360_EARLY_ENCODE")[0] == '0');
            if (early && c.keep && p.end > p.begin && p.end - p.begin <= 0x40000)
                for (u32 g = p.begin >> 16; g <= (p.end - 1) >> 16 && g < taken_back.size(); ++g) c.encode_now |= taken_back[g] >= 8;
            encoded_early += c.encode_now;
            {
                // (XBOX360_AVERAGED_FROM_PICTURE=1, the renderer's test: those bytes from the picture too.)
                static const bool from_picture = test_env("XBOX360_AVERAGED_FROM_PICTURE") && test_env("XBOX360_AVERAGED_FROM_PICTURE")[0] == '1';
                const u32 msaa = (c.reg(CTX::RB_SURFACE_INFO) >> 16) & 3, select = (c.reg(CTX::RB_COPY_CONTROL) >> 4) & 7;
                p.unlike = p.picture && !c.depth_resolve() && msaa && (select == 6 || (msaa == 1 && select == 4)) && !(c.keep && !c.encode_now) && !from_picture;
            }
            // XBOX360_STRIP_OWN=1: each strip a picture of its own too, as before 2026-12-27. 2 (a test's): every other resolve.
            static const char strips_own = test_env("XBOX360_STRIP_OWN") ? test_env("XBOX360_STRIP_OWN")[0] : '0';
            c.strip_only = strip.of && strips_own != '1' && !strips_wanted.contains(p.begin) && !(strips_own == '2' && (resolve_serial & 1));
            if (c.strip_only) p.picture = false, p.spared = true, ++strips_spared;
            if (c.recorded_tick && !c.keep && u64{p.end} <= port.ram_size) c.rare_to_set().ram_then.assign(port.ram + p.begin, port.ram + p.end);
        }
        // Up to 8 resolves a batch (XBOX360_RESOLVE_BATCH=n), handed over earlier where a
        // CPU-visible write, a wait or a full batch needs it (flush_batch's callers): each
        // batch is a submission, a fence and a retirement on the render worker, which one a
        // resolve saturated (CoD2's level: 1,700 a second). With the worker's deeper queue,
        // ~43 frames a second there from ~33 (2026-12-07; holding resolves measured slower
        // before the device thread, with the 4-deep queue).
        static const u32 per_batch = [] {
            const char *n = test_env("XBOX360_RESOLVE_BATCH");
            return n ? std::max<u32>(1, static_cast<u32>(std::strtoul(n, nullptr, 10))) : 8u;
        }();
        // Kept: its pages taken from the CPU first, then its destination's bytes read again: a CPU's store to a page it
        // shares with the resolve, made since the capture read them, is in the copy the pages come back from.
        if (p.kept && p.end > p.begin && port.keep_pages) {
            if (pending.size() > 48 && !(resolve_serial & 15) && !tidy_pending(c, why, why_size)) return false;
            std::vector<u32> taken;
            port.keep_pages(port.context, p.begin, static_cast<u32>(std::min<u64>(p.end, 0xffffffffu)), p.serial, &taken);
            // Pages the CPU had taken back from the copy this one is carried on from: RAM's bytes go over the copy's.
            p.mixed = !taken.empty();
            for (const u32 page : taken) {
                auto &b = c.rare_to_set().taken_pages.emplace_back();
                b.address = page << 12;
                std::memcpy(b.bytes.data(), port.ram + b.address, b.bytes.size());
            }
            if (auto &then = c.memory[0]; then.address == p.begin && !then.bytes.empty() && u64{then.address} + then.bytes.size() <= port.ram_size) {
                if (std::memcmp(then.bytes.data(), port.ram + then.address, then.bytes.size())) {
                    std::memcpy(then.bytes.data(), port.ram + then.address, then.bytes.size());
                    captures_renewed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        commands.push_next();
        batch_resolves = true;
        if (++resolves_held >= per_batch || batch_full()) flush_batch(5);
        jobs_unsettled = true;
        if (p.end > p.begin) {
            // Its region: a new one, or, carried on (chain), the one every pending resolve it
            // overlaps is in now (theirs joined, as the renderer joins its copies).
            p.region = ++region_count;
            if (chained) {
                std::vector<u32> joined;
                for (const auto &q : pending)
                    if (q.gpu && q.begin <= p.end && q.end >= p.begin) joined.push_back(q.region); // touching too (capture's chain)
                pending.change([&](std::vector<pending_surface> &list) {
                    for (auto &q : list)
                        if (std::find(joined.begin(), joined.end(), q.region) != joined.end()) q.region = p.region;
                });
            }
            // One entry a destination where carried on: the resolve into one pending already stands
            // for both until it retires. Else its own entry (a whole surface over a pending one not
            // GPU-kept). The copy holds more than one resolve, but a texture links to the picture
            // only where it is exactly the newest resolve's rectangle (its size, pitch and origin:
            // the same texels), and the renderer makes each resolve's picture in command order, so
            // the newest's picture stands for such a read (XBOX360_CHAIN_PICTURES=0: none, as before:
            // Tomb Raider's bloom chain, resolving into the same few destinations again and again,
            // decoded each read from the GPU copy, ~1,100 a second in its storm).
            static const bool chain_pictures = [] {
                const char *v = test_env("XBOX360_CHAIN_PICTURES");
                return !v || v[0] != '0';
            }();
            // Its picture's rectangles: those of the newest resolve into this address its picture goes on from (the same
            // surface, byte order, format and swap) and its own. Every other pending resolve over its range stands for
            // its picture no more (its bytes written over).
            pending.change([&](std::vector<pending_surface> &list) { note_rects(list, p, strip); });
            const auto same = std::find_if(pending.begin(), pending.end(), [&](const pending_surface &q) { return q.begin == p.begin && !q.hollow; });
            if (same == pending.end() || !chained) pending.push_back(p);
            else {
                p.end = std::max(p.end, same->end);
                if (!chain_pictures) p.picture = false;
                pending.change([&](std::vector<pending_surface> &list) { list[static_cast<size_t>(same - pending.begin())] = p; });
            }
            if (keep_resolves && !keep_over_budget) {
                u64 kept = 0;
                for (const auto &q : pending)
                    if (q.kept && !q.hollow) kept += q.end - q.begin;
                keep_over_budget = kept > keep_budget;
            }
            if (p.kept && swap_resolved && swap_resolved(swap_machine, p.begin, static_cast<u32>(std::min<u64>(p.end, 0xffffffffu)), p.serial)) {
                flush_batch(5);
                swap_compose(swap_machine);
            }
        }
        return true;
    }
    // Waited for: nothing reads its destination before it is in RAM (no GPU copy of it kept; a depth resolve's
    // picture, which the conversion into that copy writes, with it).
    c.gpu_memory = c.chain = false;
    if (resolve && c.depth_resolve()) c.keep_picture = false;
    commands.push_next();
    if (resolve) return hand_over(true, why, why_size);
    return !batch_full() || hand_over(false, why, why_size);
}

bool core::hand_over(bool settle, char *why, size_t why_size) {
    // A batch holding resolves (XBOX360_RESOLVE_BATCH) goes as flush_batch hands it: its job is
    // the one the next wait waits for.
    u64 job;
    if (batch_resolves || zpd_unhanded) {
        flush_batch(7);
        job = pending_job;
    } else {
        job = renderer.flush(renderer.context, commands);
        handed_job = std::max(handed_job, job);
        commands.clear();
    }
    if (!settle) return true;
    return renderer.settle(renderer.context, job, port.ram, port.ram_size, why, why_size);
}

} // namespace XBOX360::XENOS
