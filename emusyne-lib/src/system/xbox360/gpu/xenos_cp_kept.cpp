// Resolves kept on the GPU and not yet in RAM: handed over, left to an export, put into RAM where the CPU comes for them.
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#define XXH_INLINE_ALL
#include "helpers/emu_rdtsc.h"
#include "xenos_texture.h"
#include "vendor/xxhash/xxhash.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xenos_cp.h"
#include "xenos_dump.h"
#include "xenos_export.h"

namespace XBOX360::XENOS {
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
} // namespace XBOX360::XENOS
