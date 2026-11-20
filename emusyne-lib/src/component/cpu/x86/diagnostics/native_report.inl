#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "../x86.h"
#include "../x86_internal.h"
#include "../native/native_jit.h"

namespace X86 {

#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_CI_NATIVE_CCALL_PROFILE) || defined(PC_CODE_WRITE_PROFILE)
template<variants V>
void core<V>::dump_native_stats() {
#if defined(PC_CI_RUNTIME_PROFILES)
    const auto top = [](const char *title, const char *label,
                        const std::unordered_map<u64, u64> &counts) {
        if (counts.empty()) return;
        std::vector<std::pair<u64, u64>> sites(counts.begin(), counts.end());
        std::sort(sites.begin(), sites.end(),
                  [](const auto &a, const auto &b) { return a.second > b.second; });
        u64 total = 0;
        for (const auto &site : sites) total += site.second;
        fprintf(stderr, "\n=== %s ===\nsites=%zu count=%llu (mode: 1 native, 2 V86, 4 PE, 8 CS32)\n",
                title, sites.size(), static_cast<unsigned long long>(total));
        for (size_t n = 0; n < sites.size() && n < 40; ++n)
            fprintf(stderr, "  %s=%08llx mode=%llx count=%llu (%.2f%%)\n", label,
                    static_cast<unsigned long long>(sites[n].first & 0xffffffffu),
                    static_cast<unsigned long long>(sites[n].first >> 32),
                    static_cast<unsigned long long>(sites[n].second),
                    100.0 * static_cast<f64>(sites[n].second) / static_cast<f64>(total));
    };
    top("code-page store faults finished in place, by storing EIP", "eip",
        code_store_fault_sites);
    top("code-version bumps, by writing EIP", "eip", code_bump_sites);
    top("code-version bumps, by written physical address", "phys", code_bump_targets);
    if (!interrupt_census.empty()) {
        std::vector<std::pair<u64, u64>> rows(interrupt_census.begin(), interrupt_census.end());
        std::sort(rows.begin(), rows.end(),
                  [](const auto &a, const auto &b) { return a.second > b.second; });
        u64 total = 0;
        for (const auto &row : rows) total += row.second;
        fprintf(stderr, "\n=== real-mode/V86 interrupt deliveries: %llu ===\n",
                static_cast<unsigned long long>(total));
        for (size_t n = 0; n < rows.size() && n < 40; ++n)
            fprintf(stderr, "  int=%02llx kind=%llu ah=%02llx return=%08llx count=%llu\n",
                    static_cast<unsigned long long>(rows[n].first >> 56),
                    static_cast<unsigned long long>((rows[n].first >> 48) & 0xff),
                    static_cast<unsigned long long>((rows[n].first >> 40) & 0xff),
                    static_cast<unsigned long long>(rows[n].first & 0xffffffffu),
                    static_cast<unsigned long long>(rows[n].second));
    }
#endif
#if defined(PC_CODE_WRITE_PROFILE)
    if (!code_write_frames.empty()) {
        fprintf(stderr, "\n=== decoded-code-page writes by emulated frame ===\n");
        const auto report = [&](const char *name, auto member) {
            std::vector<u64> sorted;
            sorted.reserve(code_write_frames.size());
            u64 total = 0, zero = 0, maximum = 0;
            size_t max_frame = 0;
            for (size_t n = 0; n < code_write_frames.size(); n++) {
                const u64 value = code_write_frames[n].*member;
                sorted.push_back(value);
                total += value;
                zero += value == 0;
                if (value > maximum) { maximum = value; max_frame = n + 1; }
            }
            std::sort(sorted.begin(), sorted.end());
            const auto pct = [&](u32 p) { return sorted[((sorted.size() - 1) * p) / 100]; };
            fprintf(stderr,
                    "  %-14s total=%llu mean=%10.2f p50=%llu p95=%llu p99=%llu "
                    "max=%llu@frame%zu zero=%llu\n",
                    name, static_cast<unsigned long long>(total),
                    static_cast<f64>(total) / static_cast<f64>(sorted.size()),
                    static_cast<unsigned long long>(pct(50)),
                    static_cast<unsigned long long>(pct(95)),
                    static_cast<unsigned long long>(pct(99)),
                    static_cast<unsigned long long>(maximum), max_frame,
                    static_cast<unsigned long long>(zero));
        };
        fprintf(stderr, "  samples=%zu (set PC_CODE_WRITE_PROFILE_TRACE=1 for exact frame rows)\n",
                code_write_frames.size());
        report("page-touches", &code_write_frame_sample::touches);
        report("bytes", &code_write_frame_sample::bytes);
        report("unique-pages", &code_write_frame_sample::unique_pages);
        report("decoded-span", &code_write_frame_sample::span_hits);
        report("offspan", &code_write_frame_sample::offspan);
        report("version-bumps", &code_write_frame_sample::version_bumps);
        report("unique-bumped", &code_write_frame_sample::unique_bumped_pages);
        u64 touches = 0, unique = 0, span = 0, offspan = 0, bumps = 0, unique_bumped = 0;
        for (const auto &f : code_write_frames) {
            touches += f.touches;
            unique += f.unique_pages;
            span += f.span_hits;
            offspan += f.offspan;
            bumps += f.version_bumps;
            unique_bumped += f.unique_bumped_pages;
        }
        fprintf(stderr,
                "  derived: repeated-page-touches=%llu (%.2f%%) offspan=%llu (%.2f%%) "
                "versioned=%llu (%.2f%%) repeated-version-writes=%llu (%.2f%%)\n",
                static_cast<unsigned long long>(touches - unique),
                touches ? 100.0 * static_cast<f64>(touches - unique) / touches : 0.0,
                static_cast<unsigned long long>(offspan),
                touches ? 100.0 * static_cast<f64>(offspan) / touches : 0.0,
                static_cast<unsigned long long>(bumps),
                touches ? 100.0 * static_cast<f64>(bumps) / touches : 0.0,
                static_cast<unsigned long long>(bumps - unique_bumped),
                bumps ? 100.0 * static_cast<f64>(bumps - unique_bumped) / bumps : 0.0);
        if (code_write_profile_split_valid &&
            code_write_profile_split <= code_write_frames.size()) {
            const auto range = [&](const char *name, size_t begin, size_t end) {
                code_write_frame_sample sum{};
                std::vector<u64> touch_dist, bump_dist;
                touch_dist.reserve(end - begin);
                bump_dist.reserve(end - begin);
                for (size_t n = begin; n < end; n++) {
                    const auto &f = code_write_frames[n];
                    sum.touches += f.touches;
                    sum.bytes += f.bytes;
                    sum.unique_pages += f.unique_pages;
                    sum.span_hits += f.span_hits;
                    sum.offspan += f.offspan;
                    sum.version_bumps += f.version_bumps;
                    sum.unique_bumped_pages += f.unique_bumped_pages;
                    touch_dist.push_back(f.touches);
                    bump_dist.push_back(f.version_bumps);
                }
                std::sort(touch_dist.begin(), touch_dist.end());
                std::sort(bump_dist.begin(), bump_dist.end());
                const auto pct = [](const std::vector<u64> &v, u32 p) {
                    return v.empty() ? 0 : v[((v.size() - 1) * p) / 100];
                };
                const f64 frames = static_cast<f64>(end - begin);
                fprintf(stderr,
                        "  range %-9s frames=%zu touches=%llu mean=%.1f p50=%llu p95=%llu "
                        "unique=%llu mean=%.2f bumps=%llu mean=%.1f p50=%llu p95=%llu "
                        "unique-bumped=%llu mean=%.2f "
                        "offspan=%llu\n",
                        name, end - begin, static_cast<unsigned long long>(sum.touches),
                        frames ? sum.touches / frames : 0.0,
                        static_cast<unsigned long long>(pct(touch_dist, 50)),
                        static_cast<unsigned long long>(pct(touch_dist, 95)),
                        static_cast<unsigned long long>(sum.unique_pages),
                        frames ? sum.unique_pages / frames : 0.0,
                        static_cast<unsigned long long>(sum.version_bumps),
                        frames ? sum.version_bumps / frames : 0.0,
                        static_cast<unsigned long long>(pct(bump_dist, 50)),
                        static_cast<unsigned long long>(pct(bump_dist, 95)),
                        static_cast<unsigned long long>(sum.unique_bumped_pages),
                        frames ? sum.unique_bumped_pages / frames : 0.0,
                        static_cast<unsigned long long>(sum.offspan));
            };
            range("pre-reset", 0, code_write_profile_split);
            range("post-reset", code_write_profile_split, code_write_frames.size());
        }
    }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    if (count_ctrans) {
        auto Pp = [&](u8 op) { return ctrans_op[op]; };
        auto Fo = [&](u8 o2) { return ctrans_op0f[o2]; };
        const u64 seg = Pp(0x8E) + Pp(0x07) + Pp(0x17) + Pp(0x1F) + Pp(0xC4) + Pp(0xC5) +
                        Fo(0xA1) + Fo(0xA9) + Fo(0xB2) + Fo(0xB4) + Fo(0xB5);
        const u64 farx = Pp(0x9A) + Pp(0xEA) + Pp(0xCA) + Pp(0xCB);
        const u64 intr = Pp(0xCC) + Pp(0xCD) + Pp(0xCE) + Pp(0xCF);
        const u64 crdr = Fo(0x20) + Fo(0x21) + Fo(0x22) + Fo(0x23);
        const u64 sysd = Fo(0x00) + Fo(0x01);
        const u64 popf = Pp(0x9D), hlt = Pp(0xF4);
        u64 x87 = 0; for (u32 o = 0xD8; o <= 0xDF; o++) x87 += ctrans_op[o];
        u64 str = 0; for (u32 o = 0xA4; o <= 0xA7; o++) str += ctrans_op[o];
        for (u32 o = 0xAA; o <= 0xAF; o++) str += ctrans_op[o];
        u64 tot = 0; for (u32 o = 0; o < 256; o++) tot += ctrans_op[o];
        const u64 cls = seg + farx + intr + crdr + sysd + popf + hlt + x87 + str;
        fprintf(stderr,
                "\n=== native->C fallback instructions by class (%llu total: %llu compiled-C "
                "calls + %llu generic; divide by gameplay seconds for transitions/s) ===\n",
                static_cast<unsigned long long>(tot),
                static_cast<unsigned long long>(ctrans_ccall_total),
                static_cast<unsigned long long>(ctrans_generic_total));
        fprintf(stderr,
                "  cached-chain guard misses: no-host-MMU=%llu required-mask=%llu\n",
                static_cast<unsigned long long>(ctrans_chain_guard_no_host_mmu),
                static_cast<unsigned long long>(ctrans_chain_guard_required_mask));
        const struct { const char *nm; u64 v; } cats[] = {
            {"segment-load", seg}, {"far-xfer", farx}, {"int/iret", intr}, {"mov-cr/dr", crdr},
            {"sys-desc", sysd}, {"popf", popf}, {"hlt", hlt}, {"x87", x87}, {"string", str},
            {"(other)", tot > cls ? tot - cls : 0},
        };
        for (const auto &c : cats)
            if (c.v)
                fprintf(stderr, "  %-13s %14llu  %7.4f%%\n", c.nm,
                        static_cast<unsigned long long>(c.v),
                        tot ? 100.0 * static_cast<f64>(c.v) / static_cast<f64>(tot) : 0.0);
        std::array<std::pair<u64, u32>, 512> hist{};
        for (u32 o = 0; o < 256; o++) hist[o] = {ctrans_op[o], o};
        for (u32 o = 0; o < 256; o++) hist[256 + o] = {ctrans_op0f[o], 256 + o};
        std::sort(hist.begin(), hist.end(), [](auto &a, auto &b) { return a.first > b.first; });
        fprintf(stderr, "  top transition opcodes:");
        for (u32 i = 0; i < 12 && hist[i].first; i++)
            fprintf(stderr, " %s%02x=%llu", hist[i].second >= 256 ? "0F" : "", hist[i].second & 0xFF,
                    static_cast<unsigned long long>(hist[i].first));
        fputc('\n', stderr);
        if (!ctrans_frames.empty()) {
            const auto report = [&](const char *name, auto member) {
                std::vector<u64> sorted;
                sorted.reserve(ctrans_frames.size());
                u64 sampled = 0, zero = 0;
                for (const auto &f : ctrans_frames) {
                    const u64 n = f.*member;
                    sorted.push_back(n);
                    sampled += n;
                    zero += n == 0;
                }
                std::sort(sorted.begin(), sorted.end());
                const auto pct = [&](u32 p) { return sorted[((sorted.size() - 1) * p) / 100]; };
                fprintf(stderr,
                        "  per-frame %-17s total=%llu mean=%9.2f p50=%llu p95=%llu "
                        "p99=%llu max=%llu zero=%llu\n",
                        name, static_cast<unsigned long long>(sampled),
                        static_cast<f64>(sampled) / static_cast<f64>(sorted.size()),
                        static_cast<unsigned long long>(pct(50)),
                        static_cast<unsigned long long>(pct(95)),
                        static_cast<unsigned long long>(pct(99)),
                        static_cast<unsigned long long>(sorted.back()),
                        static_cast<unsigned long long>(zero));
            };
            fprintf(stderr, "  per-frame samples: %zu\n", ctrans_frames.size());
            report("compiled-C-calls", &ctrans_frame_sample::ccall);
            report("generic-fallback", &ctrans_frame_sample::generic);
            report("native-block-entries", &ctrans_frame_sample::native_blocks);
            report("native-instructions", &ctrans_frame_sample::native_cells);
            report("CI-block-entries", &ctrans_frame_sample::ci_blocks);
            report("CI-instructions", &ctrans_frame_sample::ci_cells);
            report("native-x87", &ctrans_frame_sample::native_x87);
            report("CI-x87", &ctrans_frame_sample::ci_x87);
            const auto coverage = [&](const char *name, auto native_member, auto ci_member) {
                std::vector<f64> sorted;
                sorted.reserve(ctrans_frames.size());
                f64 sum = 0.0;
                for (const auto &f : ctrans_frames) {
                    const u64 native = f.*native_member;
                    const u64 ci = f.*ci_member;
                    const f64 pct = native + ci
                        ? 100.0 * static_cast<f64>(native) /
                              static_cast<f64>(native + ci)
                        : 0.0;
                    sorted.push_back(pct);
                    sum += pct;
                }
                std::sort(sorted.begin(), sorted.end());
                const auto pct = [&](u32 p) {
                    return sorted[((sorted.size() - 1) * p) / 100];
                };
                fprintf(stderr,
                        "  per-frame %-17s mean=%7.3f%% worst=%7.3f%% p01=%7.3f%% "
                        "p50=%7.3f%% p95=%7.3f%% best=%7.3f%%\n",
                        name, sum / static_cast<f64>(sorted.size()), sorted.front(), pct(1),
                        pct(50), pct(95), sorted.back());
            };
            coverage("native-block-cover", &ctrans_frame_sample::native_blocks,
                     &ctrans_frame_sample::ci_blocks);
            coverage("native-insn-cover", &ctrans_frame_sample::native_cells,
                     &ctrans_frame_sample::ci_cells);
            if (const auto &value = execution_options.profiles.frame_split) {
                const size_t split = std::min<size_t>(*value,
                                                      ctrans_frames.size());
                const auto range_coverage = [&](const char *range, size_t begin, size_t end,
                                                auto native_member, auto ci_member) {
                    u64 native_total = 0, ci_total = 0;
                    f64 frame_sum = 0.0;
                    for (size_t n = begin; n < end; n++) {
                        const u64 native = ctrans_frames[n].*native_member;
                        const u64 ci = ctrans_frames[n].*ci_member;
                        native_total += native;
                        ci_total += ci;
                        frame_sum += native + ci
                            ? 100.0 * static_cast<f64>(native) /
                                  static_cast<f64>(native + ci)
                            : 0.0;
                    }
                    fprintf(stderr,
                            "  per-frame-range %-12s samples=%zu weighted=%7.3f%% "
                            "frame-mean=%7.3f%% native=%llu ci=%llu\n",
                            range, end - begin,
                            native_total + ci_total
                                ? 100.0 * static_cast<f64>(native_total) /
                                      static_cast<f64>(native_total + ci_total)
                                : 0.0,
                            end > begin ? frame_sum / static_cast<f64>(end - begin) : 0.0,
                            static_cast<unsigned long long>(native_total),
                            static_cast<unsigned long long>(ci_total));
                };
                range_coverage("pre-split-insn", 0, split,
                               &ctrans_frame_sample::native_cells,
                               &ctrans_frame_sample::ci_cells);
                range_coverage("post-split-insn", split, ctrans_frames.size(),
                               &ctrans_frame_sample::native_cells,
                               &ctrans_frame_sample::ci_cells);
                range_coverage("pre-split-blk", 0, split,
                               &ctrans_frame_sample::native_blocks,
                               &ctrans_frame_sample::ci_blocks);
                range_coverage("post-split-blk", split, ctrans_frames.size(),
                               &ctrans_frame_sample::native_blocks,
                               &ctrans_frame_sample::ci_blocks);
            }
        } else {
            fprintf(stderr, "  per-frame: no completed frame samples\n");
        }
    }
#endif

#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_CI_NATIVE_CCALL_PROFILE)
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st) return;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->compile_time_report && !st->compile_report) {
            const u64 total_ns = st->compile_ns_total.load(std::memory_order_relaxed);
            const u64 game_ns = st->gameplay_compile_base_valid
                ? total_ns - st->gameplay_compile_ns_base
                : 0;
            fprintf(stderr,
                    "[x86-native-compile-time] total=%.3f ms gameplay=%.3f ms compiles=%llu "
                    "gameplay-compiles=%llu\n",
                    static_cast<f64>(total_ns) / 1e6,
                    static_cast<f64>(game_ns) / 1e6,
                    static_cast<unsigned long long>(st->compiles.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(
                        st->gameplay_compile_base_valid
                            ? st->compiles.load(std::memory_order_relaxed) -
                                  st->gameplay_compiles_base
                            : 0));
        }
        if (st->compile_stage_report) {
            const auto report_stages = [](const char *scope, u64 snapshots, u64 compiles,
                                          u64 adopts, u64 snapshot_ns, u64 frontend_ns,
                                          u64 mir_ns, u64 finalize_ns, u64 adopt_ns) {
                const u64 compile_ns = frontend_ns + mir_ns + finalize_ns;
                const auto share = [compile_ns](u64 n) {
                    return compile_ns ? 100.0 * static_cast<f64>(n) /
                                            static_cast<f64>(compile_ns)
                                      : 0.0;
                };
                fprintf(stderr,
                        "[x86-native-compile-stages] %s snapshots=%llu compiles=%llu adopts=%llu "
                        "snapshot=%.3fms frontend=%.3fms(%.1f%%) mir=%.3fms(%.1f%%) "
                        "finalize=%.3fms(%.1f%%) adopt=%.3fms\n",
                        scope, static_cast<unsigned long long>(snapshots),
                        static_cast<unsigned long long>(compiles),
                        static_cast<unsigned long long>(adopts),
                        static_cast<f64>(snapshot_ns) / 1e6,
                        static_cast<f64>(frontend_ns) / 1e6, share(frontend_ns),
                        static_cast<f64>(mir_ns) / 1e6, share(mir_ns),
                        static_cast<f64>(finalize_ns) / 1e6, share(finalize_ns),
                        static_cast<f64>(adopt_ns) / 1e6);
            };
            const u64 snapshots = st->snapshot_count;
            const u64 compiles = st->compiles.load(std::memory_order_relaxed);
            const u64 adopts = st->adopt_count.load(std::memory_order_relaxed);
            const u64 snapshot_ns = st->snapshot_ns_total.load(std::memory_order_relaxed);
            const u64 frontend_ns = st->frontend_ns_total.load(std::memory_order_relaxed);
            const u64 mir_ns = st->mir_ns_total.load(std::memory_order_relaxed);
            const u64 finalize_ns = st->finalize_ns_total.load(std::memory_order_relaxed);
            const u64 adopt_ns = st->adopt_ns_total.load(std::memory_order_relaxed);
            report_stages("whole", snapshots, compiles, adopts, snapshot_ns, frontend_ns,
                          mir_ns, finalize_ns, adopt_ns);
            if (st->gameplay_compile_base_valid)
                report_stages(
                    "gameplay", snapshots - st->gameplay_snapshot_count_base,
                    compiles - st->gameplay_compiles_base,
                    adopts - st->gameplay_adopt_count_base,
                    snapshot_ns - st->gameplay_snapshot_ns_base,
                    frontend_ns - st->gameplay_frontend_ns_base,
                    mir_ns - st->gameplay_mir_ns_base,
                    finalize_ns - st->gameplay_finalize_ns_base,
                    adopt_ns - st->gameplay_adopt_ns_base);
        }
        if (st->compile_report) {
            const u64 total_ns = st->compile_ns_total.load(std::memory_order_relaxed);
            const u64 game_ns = st->gameplay_compile_base_valid
                ? total_ns - st->gameplay_compile_ns_base
                : 0;
            fprintf(stderr,
                    "[x86-native-compile] total=%.3f ms gameplay=%.3f ms compiles=%llu "
                    "gameplay-compiles=%llu\n",
                    static_cast<f64>(total_ns) / 1e6,
                    static_cast<f64>(game_ns) / 1e6,
                    static_cast<unsigned long long>(st->compiles.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(
                        st->gameplay_compile_base_valid
                            ? st->compiles.load(std::memory_order_relaxed) -
                                  st->gameplay_compiles_base
                            : 0));

            if (st->gameplay_compile_base_valid) {
                const u64 submitted = st->submitted.load(std::memory_order_relaxed);
                const u64 completed = st->completed.load(std::memory_order_relaxed);
                const u64 game_submitted = submitted - st->gameplay_submitted_base;
                const u64 game_completed = completed - st->gameplay_completed_base;
                const u64 outstanding_end = submitted > completed ? submitted - completed : 0;
                fprintf(stderr,
                        "[x86-native-gameplay] outstanding-start=%llu submitted=%llu "
                        "completed=%llu outstanding-end=%llu adopted=%llu new-identities=%llu "
                        "reattaches=%llu cold-submitted=%llu promoted=%llu raw-promotions=%llu "
                        "checked-promotions=%llu q4-recompiles=%llu\n",
                        static_cast<unsigned long long>(st->gameplay_outstanding_base),
                        static_cast<unsigned long long>(game_submitted),
                        static_cast<unsigned long long>(game_completed),
                        static_cast<unsigned long long>(outstanding_end),
                        static_cast<unsigned long long>(st->adopted - st->gameplay_adopted_base),
                        static_cast<unsigned long long>(st->attaches - st->gameplay_attaches_base),
                        static_cast<unsigned long long>(st->reattaches - st->gameplay_reattaches_base),
                        static_cast<unsigned long long>(st->cold_submitted - st->gameplay_cold_base),
                        static_cast<unsigned long long>(st->promoted_pops.load(std::memory_order_relaxed) -
                                                        st->gameplay_promoted_base),
                        static_cast<unsigned long long>(st->raw_write_promotions -
                                                        st->gameplay_raw_promotions_base),
                        static_cast<unsigned long long>(st->checked_memory_promotions -
                                                        st->gameplay_checked_base),
                        static_cast<unsigned long long>(st->q4_recompiles - st->gameplay_q4_base));
                fprintf(stderr,
                        "[x86-native-gameplay-identities] new-entry-address=%llu "
                        "changed-content=%llu new-shape-or-mode=%llu frame=%u\n",
                        static_cast<unsigned long long>(st->gameplay_new_physical),
                        static_cast<unsigned long long>(st->gameplay_new_content),
                        static_cast<unsigned long long>(st->gameplay_new_shape),
                        st->compile_report_frame.load(std::memory_order_relaxed));
            }

            const auto report_wait = [&](const char *scope, bool gameplay_only) {
                std::vector<u32> waits;
                u64 compile_ns = 0;
                {
                    std::lock_guard<std::mutex> lk(st->compile_report_m);
                    waits.reserve(st->compile_report_samples.size());
                    for (const auto &sample : st->compile_report_samples) {
                        if (gameplay_only && !sample.gameplay) continue;
                        waits.push_back(sample.complete_frame >= sample.enqueue_frame
                            ? sample.complete_frame - sample.enqueue_frame : 0);
                        compile_ns += sample.compile_ns;
                    }
                }
                std::sort(waits.begin(), waits.end());
                u64 sum = 0;
                for (u32 wait : waits) sum += wait;
                const auto percentile = [&](f64 q) -> u32 {
                    if (waits.empty()) return 0;
                    const size_t n = std::min(waits.size() - 1,
                        static_cast<size_t>(q * static_cast<f64>(waits.size() - 1)));
                    return waits[n];
                };
                u64 bucket[10]{};
                for (u32 wait : waits) {
                    const size_t b = wait == 0 ? 0 : wait == 1 ? 1 : wait <= 3                            ? 2 :
                        wait <= 7                            ? 3 : wait <= 15                           ? 4 : wait <= 31                           ? 5 :
                        wait <= 63                           ? 6 : wait <= 127                          ? 7 : wait <= 255                          ? 8 : 9;
                    bucket[b]++;
                }
                fprintf(stderr,
                        "[x86-native-wait:%s] count=%zu mean=%.1f median=%u p95=%u p99=%u "
                        "max=%u compile=%.3f-ms\n",
                        scope, waits.size(),
                        waits.empty() ? 0.0 : static_cast<f64>(sum) / waits.size(),
                        percentile(0.50), percentile(0.95), percentile(0.99),
                        waits.empty() ? 0 : waits.back(), static_cast<f64>(compile_ns) / 1e6);
                fprintf(stderr,
                        "[x86-native-wait:%s] frames 0:%llu 1:%llu 2-3:%llu 4-7:%llu "
                        "8-15:%llu 16-31:%llu 32-63:%llu 64-127:%llu 128-255:%llu 256+:%llu\n",
                        scope,
                        static_cast<unsigned long long>(bucket[0]),
                        static_cast<unsigned long long>(bucket[1]),
                        static_cast<unsigned long long>(bucket[2]),
                        static_cast<unsigned long long>(bucket[3]),
                        static_cast<unsigned long long>(bucket[4]),
                        static_cast<unsigned long long>(bucket[5]),
                        static_cast<unsigned long long>(bucket[6]),
                        static_cast<unsigned long long>(bucket[7]),
                        static_cast<unsigned long long>(bucket[8]),
                        static_cast<unsigned long long>(bucket[9]));
            };
            report_wait("whole-run", false);
            report_wait("gameplay-submitted", true);

            static constexpr u32 heat_limit[] = {
                3, 7, 15, 31, 63, 127, 255, 511, 1023, 4095, UINT32_MAX,
            };
            std::unordered_map<const typename J::native_block *, u64> report_compile_ns;
            {
                std::lock_guard<std::mutex> lk(st->compile_report_m);
                report_compile_ns.reserve(st->compile_report_samples.size());
                for (const auto &sample : st->compile_report_samples)
                    report_compile_ns[sample.block] = sample.compile_ns;
            }
            std::unordered_set<const typename J::native_block *> decoded_current;
            for_each_retained_decoded([&decoded_current](decoded_block &decoded) {
                if (decoded.valid && decoded.native)
                    decoded_current.insert(
                        static_cast<const typename J::native_block *>(decoded.native));
            });
            const auto report_unadopted = [&](const char *scope,
                                               const std::vector<typename J::native_block *> *selected) {
                u64 heat_bucket[std::size(heat_limit)]{};
                u64 unadopted = 0, heat_sum = 0, post_enqueue_sum = 0, compile_ns = 0;
                u64 current_decoded = 0;
                u32 heat_min = UINT32_MAX, heat_max = 0;
                const auto note = [&](const typename J::native_block *nb) {
                        if (!nb || nb->state != 0 ||
                            nb->async_state.load(std::memory_order_acquire) != 2)
                            return;
                        const u32 heat = nb->hotness.load(std::memory_order_relaxed);
                        unadopted++;
                        heat_sum += heat;
                        post_enqueue_sum += heat >= nb->enqueue_hotness
                            ? heat - nb->enqueue_hotness : 0;
                        if (const auto it = report_compile_ns.find(nb); it != report_compile_ns.end())
                            compile_ns += it->second;
                        current_decoded += decoded_current.contains(nb);
                        heat_min = std::min(heat_min, heat);
                        heat_max = std::max(heat_max, heat);
                        for (size_t bucket = 0; bucket < std::size(heat_limit); bucket++)
                            if (heat <= heat_limit[bucket]) {
                                heat_bucket[bucket]++;
                                break;
                            }
                };
                if (selected) {
                    for (const auto *nb : *selected) note(nb);
                } else {
                    for (const auto &family_slot : st->cache) {
                        const auto *family = family_slot.second.get();
                        if (!family) continue;
                        for (const auto &precision_slots : family->artifact)
                            for (const auto &artifact_slot : precision_slots)
                                note(artifact_slot.get());
                    }
                }
                fprintf(stderr,
                        "[x86-native-unadopted:%s] count=%llu heat-min=%u heat-mean=%.1f "
                        "heat-max=%u post-enqueue-mean=%.1f compile=%.3f-ms current-decoded=%llu\n",
                        scope, static_cast<unsigned long long>(unadopted),
                        unadopted ? heat_min : 0,
                        unadopted ? static_cast<f64>(heat_sum) / unadopted : 0.0,
                        heat_max,
                        unadopted ? static_cast<f64>(post_enqueue_sum) / unadopted : 0.0,
                        static_cast<f64>(compile_ns) / 1e6,
                        static_cast<unsigned long long>(current_decoded));
                fprintf(stderr,
                        "[x86-native-unadopted:%s] heat-buckets <=3:%llu 4-7:%llu 8-15:%llu "
                        "16-31:%llu 32-63:%llu 64-127:%llu 128-255:%llu 256-511:%llu "
                        "512-1023:%llu 1024-4095:%llu >=4096:%llu\n",
                        scope,
                        static_cast<unsigned long long>(heat_bucket[0]),
                        static_cast<unsigned long long>(heat_bucket[1]),
                        static_cast<unsigned long long>(heat_bucket[2]),
                        static_cast<unsigned long long>(heat_bucket[3]),
                        static_cast<unsigned long long>(heat_bucket[4]),
                        static_cast<unsigned long long>(heat_bucket[5]),
                        static_cast<unsigned long long>(heat_bucket[6]),
                        static_cast<unsigned long long>(heat_bucket[7]),
                        static_cast<unsigned long long>(heat_bucket[8]),
                        static_cast<unsigned long long>(heat_bucket[9]),
                        static_cast<unsigned long long>(heat_bucket[10]));
            };
            report_unadopted("whole-run", nullptr);
            report_unadopted("gameplay-submitted", &st->gameplay_submitted_artifacts);
        }
        if (st->stage_census)
            fprintf(stderr,
                    "p24-census: stage_fault=%llu fstore=%llu fstore-bytes=%llu "
                    "raw-stage=%llu raw-flag-bytes=%llu raw-fixed-meta-stores=%llu "
                    "fault-sites=%zu code-offspan=%llu\n",
                    static_cast<unsigned long long>(st->sc_stage_fault),
                    static_cast<unsigned long long>(st->sc_fstore),
                    static_cast<unsigned long long>(st->sc_fstore_bytes),
                    static_cast<unsigned long long>(st->sc_raw_stage),
                    static_cast<unsigned long long>(st->sc_raw_flag_bytes),
                    static_cast<unsigned long long>(st->fault_site_meta ? 0 : st->sc_raw_stage * 7),
                    st->fault_sites_published,
                    static_cast<unsigned long long>(st->sc_code_offspan));
        if (st->flag_census)
            fprintf(stderr,
                    "nzcv-census: producer=%llu mrs=%llu commit=%llu "
                    "pstate-bool=%llu pstate-branch=%llu packed-branch=%llu "
                    "cfg-branch=%llu cfg-restore=%llu\n"
                    "nzcv-mrs-source: clobber=%llu branch=%llu call=%llu partial=%llu "
                    "raw-fault=%llu cond=%llu boundary=%llu other=%llu\n",
                    static_cast<unsigned long long>(st->sc_nzcv_producer),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs),
                    static_cast<unsigned long long>(st->sc_nzcv_commit),
                    static_cast<unsigned long long>(st->sc_nzcv_pstate_bool),
                    static_cast<unsigned long long>(st->sc_nzcv_pstate_branch),
                    static_cast<unsigned long long>(st->sc_nzcv_packed_branch),
                    static_cast<unsigned long long>(st->sc_nzcv_cfg_branch),
                    static_cast<unsigned long long>(st->sc_nzcv_cfg_restore),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[0]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[1]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[2]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[3]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[4]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[5]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[6]),
                    static_cast<unsigned long long>(st->sc_nzcv_mrs_reason[7]));
        if (st->admission_census) {
            using admission_sample = typename J::admission_frame_sample;
            admission_sample total{};
            for (const auto &frame : st->admission_frames) {
                total.rejected += frame.rejected;
                total.mask_rejected += frame.mask_rejected;
                total.x87_rejected += frame.x87_rejected;
                total.mmx_rejected += frame.mmx_rejected;
                total.native_entries += frame.native_entries;
                for (u32 n = 0; n < J::AR_COUNT; n++)
                    total.reasons[n] += frame.reasons[n];
                for (u32 n = 0; n < J::LNL_COUNT; n++)
                    total.link_not_live[n] += frame.link_not_live[n];
                for (u32 n = 0; n < J::ARR_COUNT; n++)
                    total.rejected_artifact[n] += frame.rejected_artifact[n];
                for (u32 n = 0; n < 512; n++)
                    total.rejected_opcode[n] += frame.rejected_opcode[n];
                for (u32 n = 0; n < 64; n++) total.mask_bits[n] += frame.mask_bits[n];
            }
            const auto distribution = [&](const char *name, auto member) {
                std::vector<u64> values;
                values.reserve(st->admission_frames.size());
                u64 sum = 0;
                for (const auto &frame : st->admission_frames) {
                    const u64 value = frame.*member;
                    values.push_back(value);
                    sum += value;
                }
                std::sort(values.begin(), values.end());
                const auto percentile = [&](u32 p) {
                    return values.empty() ? 0ull
                        : values[((values.size() - 1) * p) / 100];
                };
                fprintf(stderr,
                        "  per-frame %-12s total=%llu mean=%.3f p95=%llu p99=%llu worst=%llu\n",
                        name, static_cast<unsigned long long>(sum),
                        values.empty() ? 0.0 : static_cast<f64>(sum) / values.size(),
                        static_cast<unsigned long long>(percentile(95)),
                        static_cast<unsigned long long>(percentile(99)),
                        static_cast<unsigned long long>(values.empty() ? 0 : values.back()));
            };
            fprintf(stderr,
                    "\n=== native admission census (post-gameplay reset) ===\n"
                    "frames=%zu c-visible-native-admissions=%llu rejected=%llu "
                    "c-visible-rejected-share=%.6f%% "
                    "unique=%zu x87-unique=%zu mmx-unique=%zu\n",
                    st->admission_frames.size(),
                    static_cast<unsigned long long>(total.native_entries),
                    static_cast<unsigned long long>(total.rejected),
                    total.native_entries + total.rejected
                        ? 100.0 * static_cast<f64>(total.rejected) /
                              static_cast<f64>(total.native_entries + total.rejected)
                        : 0.0,
                    st->admission_unique_rejected.size(), st->admission_unique_x87.size(),
                    st->admission_unique_mmx.size());
            distribution("rejected", &admission_sample::rejected);
            distribution("mask", &admission_sample::mask_rejected);
            distribution("x87", &admission_sample::x87_rejected);
            distribution("mmx", &admission_sample::mmx_rejected);

            static constexpr const char *reason_names[J::AR_COUNT] = {
                "entry-not-live", "entry-raw-demote", "entry-rf", "entry-bail-once",
                "entry-mask", "link-not-live", "link-raw-demote", "link-rf",
                "link-bail-once", "link-mask", "generated-guard", "deadline",
                "sync-flags", "link-null", "side-exit",
            };
            fprintf(stderr, "  reasons:");
            for (u32 n = 0; n < J::AR_COUNT; n++)
                if (total.reasons[n])
                    fprintf(stderr, " %s=%llu", reason_names[n],
                            static_cast<unsigned long long>(total.reasons[n]));
            fputc('\n', stderr);

            static constexpr const char *link_not_live_names[J::LNL_COUNT] = {
                "unsupported-mode", "mirror-alias", "no-family", "no-artifact", "cold",
                "in-flight", "compiled-unadopted", "rejected", "live-unpublished", "other",
            };
            fprintf(stderr, "  link-not-live detail:");
            for (u32 n = 0; n < J::LNL_COUNT; n++)
                if (total.link_not_live[n])
                    fprintf(stderr, " %s=%llu", link_not_live_names[n],
                            static_cast<unsigned long long>(total.link_not_live[n]));
            fputc('\n', stderr);

            static constexpr const char *artifact_reject_names[J::ARR_COUNT] = {
                "disabled-family", "ccall-disabled", "midblock-state-mutator",
                "reserved-hypercall", "other",
            };
            fprintf(stderr, "  rejected-artifact detail:");
            for (u32 n = 0; n < J::ARR_COUNT; n++)
                if (total.rejected_artifact[n])
                    fprintf(stderr, " %s=%llu", artifact_reject_names[n],
                            static_cast<unsigned long long>(total.rejected_artifact[n]));
            fputc('\n', stderr);
            fprintf(stderr, "  rejected-artifact representative opcodes:");
            for (u32 n = 0; n < 512; n++)
                if (total.rejected_opcode[n])
                    fprintf(stderr, " %s%02x=%llu", n >= 256 ? "0F" : "", n & 0xFF,
                            static_cast<unsigned long long>(total.rejected_opcode[n]));
            fputc('\n', stderr);

            const auto bit_name = [&](u32 bit, char *scratch, size_t size) -> const char * {
                static constexpr const char *seg[6] = {"ES", "CS", "SS", "DS", "FS", "GS"};
                if (bit < 6) { snprintf(scratch, size, "FLAT_%s", seg[bit]); return scratch; }
                if (bit < 12) { snprintf(scratch, size, "FLATW_%s", seg[bit - 6]); return scratch; }
                if (bit >= 16 && bit < 22) {
                    snprintf(scratch, size, "ED_%s", seg[bit - 16]); return scratch;
                }
                if (bit >= 22 && bit < 28) {
                    snprintf(scratch, size, "EDW_%s", seg[bit - 22]); return scratch;
                }
                const u64 value = 1ull << bit;
                if (value == NSM_SS32) return "SS32";
                if (value == NSM_CS4G) return "CS4G";
                if (value == NSM_PG) return "PAGING";
                if (value == NSM_AC_OFF) return "AC_OFF";
                if (value == NSM_FPU_OK) return "FPU_OK";
                if (value == NSM_FP32) return "FP32";
                if (value == NSM_FP64) return "FP64";
                if (value == NSM_FP_MASKED) return "FP_MASKED";
                if (value == NSM_X87_NARROW) return "X87_NARROW";
                if (value == NSM_X87_WIDE) return "X87_WIDE";
                if (value == NSM_HOST_MMU) return "HOST_MMU";
                if (value == NSM_EL1_DIRECT) return "EL1_DIRECT";
                if (value == NSM_PROT_NOT_V86) return "PROT_NOT_V86";
                if (value == NSM_CS32) return "CS32";
                if (value == NSM_IOPL_OK) return "IOPL_OK";
                if (value == NSM_UNADOPTED) return "UNADOPTED";
                snprintf(scratch, size, "BIT%u", bit);
                return scratch;
            };
            fprintf(stderr, "  rejected mask bits (overlap counted independently):");
            for (u32 bit = 0; bit < 64; bit++) {
                if (!total.mask_bits[bit]) continue;
                char name[24];
                fprintf(stderr, " %s=%llu", bit_name(bit, name, sizeof name),
                        static_cast<unsigned long long>(total.mask_bits[bit]));
            }
            fputc('\n', stderr);

            std::vector<std::pair<typename J::native_block *, u64>> x87_narrow_blocks(
                st->admission_x87_narrow_rejected.begin(),
                st->admission_x87_narrow_rejected.end());
            std::sort(x87_narrow_blocks.begin(), x87_narrow_blocks.end(),
                      [](const auto &a, const auto &b) { return a.second > b.second; });
            fprintf(stderr, "  top X87_NARROW-rejected blocks (%zu unique):\n",
                    x87_narrow_blocks.size());
            const size_t x87_narrow_limit = std::min<size_t>(64, x87_narrow_blocks.size());
            for (size_t rank = 0; rank < x87_narrow_limit; rank++) {
                const auto *nb = x87_narrow_blocks[rank].first;
                fprintf(stderr,
                        "    #%zu count=%llu eip=%08x phys=%08x icount=%u req=%016llx x87=",
                        rank + 1,
                        static_cast<unsigned long long>(x87_narrow_blocks[rank].second),
                        nb->dbg_eip, nb->key.physical_start, nb->icount,
                        static_cast<unsigned long long>(nb->required_mask));
                u32 offset = 0;
                bool first = true;
                for (u32 n = 0; n < nb->icount; n++) {
                    const auto &cell = nb->cells[n];
                    if (cell.opcode >= 0xD8 && cell.opcode <= 0xDF) {
                        fprintf(stderr, "%s%u:+%x/%02x.%02x/k%u", first ? "" : ",",
                                n, offset, cell.opcode, cell.modrm,
                                J::x87_inline_kind(cell));
                        first = false;
                    }
                    offset += cell.length;
                }
                fputc('\n', stderr);
            }
        }
        if (st->div_census) {
            static constexpr const char *name[6] = {
                "div8", "idiv8", "div16", "idiv16", "div32", "idiv32"};
            fprintf(stderr, "div-census segment:");
            for (u32 n = 0; n < 6; n++) {
                const u64 count = st->sc_div[n] - st->gameplay_sc_div_base[n];
                fprintf(stderr, " %s=%llu", name[n],
                        static_cast<unsigned long long>(count));
            }
            fputc('\n', stderr);
        }
        if (st->stats) {
            fprintf(stderr,
                    "\n=== x86 native tier ===\n"
                    "identities=%zu attaches=%llu reattaches=%llu compiles=%llu rejects=%llu "
                    "cap-flushes=%llu\n"
                    "async: %s workers=%zu submitted=%llu completed=%llu adopted=%llu cold=%llu "
                    "promoted=%llu peak-depth=%llu enqueue-full=%llu hot-pre-snapshot=%llu "
                    "hot-late-enqueue=%llu\n"
                    "snapshots: count=%llu bytes=%llu repeats=%llu\n"
                    "dispatch: native=%llu ci=%llu coverage=%.2f%%\n"
                    "compile: total=%.3f ms max=%.1f us mean=%.1f us mir-insns=%llu code-span=%zu KB\n",
                    st->cache.size(), static_cast<unsigned long long>(st->attaches),
                    static_cast<unsigned long long>(st->reattaches),
                    static_cast<unsigned long long>(st->compiles.load()),
                    static_cast<unsigned long long>(st->rejects.load()),
                    static_cast<unsigned long long>(st->flushes),
                    st->async ? "on" : "off", st->worker_ctx.size(),
                    static_cast<unsigned long long>(st->submitted.load()),
                    static_cast<unsigned long long>(st->completed.load()),
                    static_cast<unsigned long long>(st->adopted),
                    static_cast<unsigned long long>(st->cold_submitted),
                    static_cast<unsigned long long>(st->promoted_pops.load()),
                    static_cast<unsigned long long>(st->peak_depth.load()),
                    static_cast<unsigned long long>(st->enqueue_full.load()),
                    static_cast<unsigned long long>(st->hot_pre_snapshot_full.load()),
                    static_cast<unsigned long long>(st->hot_late_enqueue_full.load()),
                    static_cast<unsigned long long>(st->snapshot_count),
                    static_cast<unsigned long long>(st->snapshot_bytes),
                    static_cast<unsigned long long>(st->snapshot_repeats),
                    static_cast<unsigned long long>(st->entries_native),
                    static_cast<unsigned long long>(st->entries_ci),
                    st->entries_native + st->entries_ci
                        ? 100.0 * static_cast<f64>(st->entries_native) /
                              static_cast<f64>(st->entries_native + st->entries_ci)
                        : 0.0,
                    static_cast<f64>(st->compile_ns_total.load()) / 1e6,
                    static_cast<f64>(st->compile_ns_max.load()) / 1e3,
                    st->compiles.load() ? static_cast<f64>(st->compile_ns_total.load()) / 1e3 /
                                              static_cast<f64>(st->compiles.load())
                                        : 0.0,
                    static_cast<unsigned long long>(st->mir_insns.load()),
                    J::code_bytes(st) / 1024);
            fprintf(stderr, "baseline: attempts=%llu installed=%llu unsupported=%llu "
                            "publication-failures=%llu attempt-time=%.3f ms (%.1f us each)\n",
                    static_cast<unsigned long long>(st->baseline_attempts),
                    static_cast<unsigned long long>(st->baseline_compiles),
                    static_cast<unsigned long long>(st->baseline_rejects),
                    static_cast<unsigned long long>(st->baseline_publish_failures),
                    static_cast<f64>(st->baseline_attempt_ns) / 1e6,
                    st->baseline_attempts ? static_cast<f64>(st->baseline_attempt_ns) / 1e3 /
                                                static_cast<f64>(st->baseline_attempts)
                                          : 0.0);
            {
                std::vector<std::pair<u64, const std::string *>> reasons;
                for (const auto &[reason, count] : st->baseline_reject_reasons)
                    reasons.emplace_back(count, &reason);
                std::sort(reasons.begin(), reasons.end(),
                          [](const auto &a, const auto &b) { return a.first > b.first; });
                for (size_t n = 0; n < reasons.size() && n < 16; ++n)
                    fprintf(stderr, "  unsupported %llux: %s\n",
                            static_cast<unsigned long long>(reasons[n].first),
                            reasons[n].second->c_str());
            }
            if (st->gameplay_compile_base_valid) {
                const u64 game_ns = st->compile_ns_total.load() - st->gameplay_compile_ns_base;
                const u64 game_compiles = st->compiles.load() - st->gameplay_compiles_base;
                const u64 game_mir = st->mir_insns.load() - st->gameplay_mir_insns_base;
                fprintf(stderr,
                        "compile-gameplay: total=%.3f ms compiles=%llu mean=%.1f us mir-insns=%llu\n",
                        static_cast<f64>(game_ns) / 1e6,
                        static_cast<unsigned long long>(game_compiles),
                        game_compiles ? static_cast<f64>(game_ns) / 1e3 /
                                            static_cast<f64>(game_compiles)
                                      : 0.0,
                        static_cast<unsigned long long>(game_mir));
            }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG && defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
            if (execution_options.native_diagnostics.verify_fault_pins)
                fprintf(stderr,
                        "fault-pin-diag: gpr-checks=%llu gpr-mismatches=%llu "
                        "flag-checks=%llu flag-mismatches=%llu\n",
                        static_cast<unsigned long long>(native_fault_pin_checks),
                        static_cast<unsigned long long>(native_fault_pin_mismatches),
                        static_cast<unsigned long long>(native_fault_flag_checks),
                        static_cast<unsigned long long>(native_fault_flag_mismatches));
#endif
            fprintf(stderr,
                    "p23-diag: jobs=%llu pops=%llu nullpops=%llu drained=%llu cold-floor=%u "
                    "cold-limit=%u scan-total=%llu scan-mean=%.1f scan-max=%llu\n"
                    "burst: side=%llu deadline=%llu flags=%llu linknull=%llu notlive=%llu rf=%llu "
                    "mask=%llu\n",
                    static_cast<unsigned long long>(st->dbg_jobs.load()),
                    static_cast<unsigned long long>(st->dbg_pops.load()),
                    static_cast<unsigned long long>(st->dbg_nullpops.load()),
                    static_cast<unsigned long long>(st->dbg_drained.load()),
                    st->cold_floor, st->cold_limit,
                    static_cast<unsigned long long>(st->scan_items.load()),
                    st->dbg_pops.load()
                        ? static_cast<f64>(st->scan_items.load()) /
                              static_cast<f64>(st->dbg_pops.load())
                        : 0.0,
                    static_cast<unsigned long long>(st->scan_max.load()),
                    static_cast<unsigned long long>(st->bs_side),
                    static_cast<unsigned long long>(st->bs_deadline),
                    static_cast<unsigned long long>(st->bs_flags),
                    static_cast<unsigned long long>(st->bs_linknull),
                    static_cast<unsigned long long>(st->bs_notlive),
                    static_cast<unsigned long long>(st->bs_rf),
                    static_cast<unsigned long long>(st->bs_mask));
            fprintf(stderr,
                    "edges: fills=%llu refreshes=%llu ret-edge-fills=%llu mirror-va=%llu lc-fills=%llu lc-conflicts=%llu lc-refresh=%llu "
                    "(taken-edge dispatches bypass the dispatch counters); "
                    "ccall-cells=%llu p6simd-cells=%llu x87fast-cells=%llu "
                    "x87inline-cells=%llu x87-wide-compiles=%llu\n",
                    static_cast<unsigned long long>(st->edge_fills),
                    static_cast<unsigned long long>(st->edge_refreshes),
                    static_cast<unsigned long long>(st->rs_fills),
                    static_cast<unsigned long long>(st->mirror_va),
                    static_cast<unsigned long long>(st->lc_fills),
                    static_cast<unsigned long long>(st->lc_conflicts),
                    static_cast<unsigned long long>(st->lc_refreshes),
                    static_cast<unsigned long long>(st->ccall_cells.load()),
                    static_cast<unsigned long long>(st->p6simd_cells.load()),
                    static_cast<unsigned long long>(st->x87fast_cells.load()),
                    static_cast<unsigned long long>(st->x87inline_cells.load()),
                    static_cast<unsigned long long>(st->x87_wide_compiles.load()));
            fprintf(stderr,
                    "x87-fistp64-bails: empty=%llu special=%llu low=%llu high=%llu\n",
                    static_cast<unsigned long long>(st->fistp64_bail_empty),
                    static_cast<unsigned long long>(st->fistp64_bail_special),
                    static_cast<unsigned long long>(st->fistp64_bail_low),
                    static_cast<unsigned long long>(st->fistp64_bail_high));
            if (st->slowlink)
                fprintf(stderr,
                        "slow-link: entries=%u assoc=%u hits=%llu misses=%llu refills=%llu fills=%llu "
                        "conflicts=%llu refreshes=%llu\n",
                        st->sl_entries, st->sl_assoc,
                        static_cast<unsigned long long>(st->sl_hits),
                        static_cast<unsigned long long>(st->sl_misses),
                        static_cast<unsigned long long>(st->sl_refills),
                        static_cast<unsigned long long>(st->sl_fills),
                        static_cast<unsigned long long>(st->sl_conflicts),
                        static_cast<unsigned long long>(st->sl_refreshes));
            fprintf(stderr,
                    "p20-census: refresh-cs=%llu walk=%llu remap=%llu mask=%llu version=%llu "
                    "ghost=%llu q4-recompiles=%llu\n",
                    static_cast<unsigned long long>(st->lc_m_cs),
                    static_cast<unsigned long long>(st->lc_m_walk),
                    static_cast<unsigned long long>(st->lc_m_remap),
                    static_cast<unsigned long long>(st->lc_m_mask),
                    static_cast<unsigned long long>(st->lc_m_version),
                    static_cast<unsigned long long>(st->lc_m_ghost),
                    static_cast<unsigned long long>(st->q4_recompiles));
            fprintf(stderr,
                        "raw-write: defensive-rmw-commit-faults=%llu checked-tier-promotions=%llu "
                        "bails=%llu owners(exact=%llu active=%llu missing=%llu) "
                        "landings(pending=%llu missing=%llu) "
                        "ci-resume(armed=%llu consumed=%llu rejected=%llu missing-owner=%llu "
                        "post-store-exit=%llu bad-contract=%llu)\n",
                        static_cast<unsigned long long>(st->raw_commit_faults),
                        static_cast<unsigned long long>(st->raw_write_promotions),
                        static_cast<unsigned long long>(native_checked_write_bails),
                        static_cast<unsigned long long>(native_checked_write_owner_exact),
                        static_cast<unsigned long long>(native_checked_write_owner_active),
                        static_cast<unsigned long long>(native_checked_write_owner_missing),
                        static_cast<unsigned long long>(native_checked_write_land_pending),
                        static_cast<unsigned long long>(native_checked_write_land_missing),
                        static_cast<unsigned long long>(native_code_write_ci_resume_armed),
                        static_cast<unsigned long long>(native_code_write_ci_resume_consumed),
                        static_cast<unsigned long long>(native_code_write_ci_resume_rejected),
                        static_cast<unsigned long long>(native_code_write_ci_resume_missing_owner),
                        static_cast<unsigned long long>(native_code_write_ci_resume_self_write),
                        static_cast<unsigned long long>(native_code_write_ci_resume_bad_contract));
            fprintf(stderr, "checked-cells: demotions=%llu re-promotions=%llu\n",
                    static_cast<unsigned long long>(st->checked_demotions),
                    static_cast<unsigned long long>(st->checked_repromotions));
            fprintf(stderr,
                        "raw-memory-reflect: checked-memory-promotions=%llu bails=%llu "
                        "owners(exact=%llu hardlink=%llu active=%llu missing=%llu) "
                        "landings(pending=%llu fallback-or-missing=%llu) "
                        "helper-reconstruct(hits=%llu misses=%llu last-pc=%016llx kind=%u) "
                        "ci-resume(armed=%llu consumed=%llu rejected=%llu)\n",
                        static_cast<unsigned long long>(st->checked_memory_promotions),
                        static_cast<unsigned long long>(native_checked_memory_bails),
                        static_cast<unsigned long long>(native_checked_memory_owner_exact),
                        static_cast<unsigned long long>(native_checked_memory_owner_hardlink),
                        static_cast<unsigned long long>(native_checked_memory_owner_active),
                        static_cast<unsigned long long>(native_checked_memory_owner_missing),
                        static_cast<unsigned long long>(native_checked_memory_land_pending),
                        static_cast<unsigned long long>(native_checked_memory_land_missing),
                        static_cast<unsigned long long>(native_fault_helper_reconstruct_hits),
                        static_cast<unsigned long long>(native_fault_helper_reconstruct_misses),
                        static_cast<unsigned long long>(native_fault_helper_last_return_pc),
                        static_cast<u32>(native_fault_helper_last_kind),
                        static_cast<unsigned long long>(native_memory_reflect_ci_resume_armed),
                        static_cast<unsigned long long>(native_memory_reflect_ci_resume_consumed),
                        static_cast<unsigned long long>(native_memory_reflect_ci_resume_rejected));
            fprintf(stderr, "bump-census: total=%llu offspan=%llu (%.1f%% skipped)\n",
                    static_cast<unsigned long long>(bump_total),
                    static_cast<unsigned long long>(bump_offspan),
                    bump_total ? 100.0 * static_cast<f64>(bump_offspan) /
                                     static_cast<f64>(bump_total)
                               : 0.0);
            u64 tc_total = 0;
            for (u32 n = 0; n < 8; n++) tc_total += st->tc_kind[n];
            if (tc_total) {
                fprintf(stderr, "transitions (C-mediated native->native, by source terminal): total=%llu\n",
                        static_cast<unsigned long long>(tc_total));
                for (u32 n = 0; n < 8; n++)
                    if (st->tc_kind[n])
                        fprintf(stderr, "  %-8s %12llu (%5.2f%%)  cross-page=%llu\n",
                                J::term_kind_name[n],
                                static_cast<unsigned long long>(st->tc_kind[n]),
                                100.0 * static_cast<f64>(st->tc_kind[n]) /
                                    static_cast<f64>(tc_total),
                                static_cast<unsigned long long>(st->tc_xpage[n]));
            }

#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            {
                u64 rs_total = 0;
                for (u64 v : st->rs_slot) rs_total += v;
                if (rs_total) {
                    static constexpr const char *slot_name[7] = {
                        "raw", "fallback", "guarded", "validation", "ci-landing", "other", "no-hot-key"};
                    fprintf(stderr, "resolver trips by target slot at entry: total=%llu raw-after=%llu\n",
                            static_cast<unsigned long long>(rs_total),
                            static_cast<unsigned long long>(st->rs_after_raw));
                    for (u32 n = 0; n < 7; n++)
                        if (st->rs_slot[n])
                            fprintf(stderr, "  %-10s %12llu (%5.2f%%)\n", slot_name[n],
                                    static_cast<unsigned long long>(st->rs_slot[n]),
                                    100.0 * static_cast<f64>(st->rs_slot[n]) /
                                        static_cast<f64>(rs_total));
                    fprintf(stderr, "  guarded-why: stable-state=%llu fetch-A=%llu raw-demote=%llu "
                                    "eligible-now=%llu\n",
                            static_cast<unsigned long long>(st->rs_guard_why[0]),
                            static_cast<unsigned long long>(st->rs_guard_why[1]),
                            static_cast<unsigned long long>(st->rs_guard_why[2]),
                            static_cast<unsigned long long>(st->rs_guard_why[3]));
                    std::vector<std::pair<u32, std::array<u64, 3>>> top(st->rs_eip.begin(),
                                                                        st->rs_eip.end());
                    std::sort(top.begin(), top.end(),
                              [](const auto &a, const auto &b) { return a.second[0] > b.second[0]; });
                    std::vector<std::pair<u64, std::array<u64, 2>>> keys(st->rs_slow_key.begin(),
                                                                         st->rs_slow_key.end());
                    std::sort(keys.begin(), keys.end(),
                              [](const auto &a, const auto &b) { return a.second[0] > b.second[0]; });
                    fprintf(stderr, "  no-hot-key distinct (stable key, mode)=%zu top:\n", keys.size());
                    for (size_t n = 0; n < keys.size() && n < 12; n++)
                        fprintf(stderr, "    key=%016llx mode=%02llx trips=%llu\n",
                                static_cast<unsigned long long>(keys[n].first),
                                static_cast<unsigned long long>(keys[n].second[1]),
                                static_cast<unsigned long long>(keys[n].second[0]));
                    fprintf(stderr, "  distinct-eips=%zu top:\n", top.size());
                    for (size_t n = 0; n < top.size() && n < 16; n++)
                        fprintf(stderr, "    eip=%08x trips=%llu slot=%s required=%016llx\n",
                                top[n].first, static_cast<unsigned long long>(top[n].second[0]),
                                slot_name[top[n].second[1]],
                                static_cast<unsigned long long>(top[n].second[2]));
                }
            }
#endif
            u64 total_bails = 0;
            for (u32 n = 0; n < 512; n++) total_bails += st->bail[n].load();
            if (total_bails) {
                fprintf(stderr, "bail histogram (%llu rejected-block cells):",
                        static_cast<unsigned long long>(total_bails));
                for (u32 n = 0; n < 512; n++)
                    if (st->bail[n].load())
                        fprintf(stderr, " %s%02x=%llu", n >= 256 ? "0F" : "", n & 0xFF,
                                static_cast<unsigned long long>(st->bail[n].load()));
                fputc('\n', stderr);
            }
        }
#endif
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        static constexpr const char *helper_name[] = {
            "boundary-resolver", "cached-read", "cached-write", "direct-read", "direct-write",
            "rmw-resolve", "rmw-commit", "write-resolve",
            "push32", "pop32", "push16", "pop16", "ret32",
            "exact-cell", "x87-reg", "x87-mem", "x87-spill-one", "x87-spill-all",
            "x87-note",
            "div-de", "gp13",
            "mask-refresh", "irq-boundary", "segment-load", "hypercall-service"
        };
        static_assert(std::size(helper_name) == J::CPH_COUNT);
        fprintf(stderr, "generated-to-C helper entries (settled gameplay):\n");
        u64 helper_total = 0;
        for (u32 kind = 0; kind < J::CPH_COUNT; kind++) helper_total += st->ccall_helper[kind];
        const f64 helper_frames = static_cast<f64>(
            std::max<u64>(st->ccall_profile_frames, 1));
        for (u32 kind = 0; kind < J::CPH_COUNT; kind++) {
            const u64 count = st->ccall_helper[kind];
            if (!count) continue;
            fprintf(stderr, "  %-20s %12llu  %10.2f/frame  %6.2f%%\n", helper_name[kind],
                    static_cast<unsigned long long>(count), static_cast<f64>(count) / helper_frames,
                    helper_total ? 100.0 * static_cast<f64>(count) /
                                       static_cast<f64>(helper_total) : 0.0);
        }
        fprintf(stderr, "  %-20s %12llu  %10.2f/frame  (%llu frames)\n", "TOTAL",
                static_cast<unsigned long long>(helper_total),
                static_cast<f64>(helper_total) / helper_frames,
                static_cast<unsigned long long>(st->ccall_profile_frames));
            fprintf(stderr,
                "  boundary outcomes    success slow/hot=%llu/%llu  exit slow/hot=%llu/%llu\n",
                static_cast<unsigned long long>(st->ccall_boundary_success[0]),
                static_cast<unsigned long long>(st->ccall_boundary_success[1]),
                static_cast<unsigned long long>(st->ccall_boundary_exit[0]),
                static_cast<unsigned long long>(st->ccall_boundary_exit[1]));
            static constexpr const char *boundary_input_name[4] = {
                "side-exit", "synchronous", "write-validator", "aperture-resolver"};
            for (u32 n = 0; n < 4; n++)
                fprintf(stderr,
                        "    boundary-input %-17s return-ci/c=%llu return-native=%llu\n",
                        boundary_input_name[n],
                        static_cast<unsigned long long>(st->ccall_boundary_input[n][0]),
                        static_cast<unsigned long long>(st->ccall_boundary_input[n][1]));
            fprintf(stderr,
                    "    aperture-after-native fallback=%llu direct=%llu other-landing=%llu\n",
                    static_cast<unsigned long long>(st->ccall_aperture_after[0]),
                    static_cast<unsigned long long>(st->ccall_aperture_after[1]),
                    static_cast<unsigned long long>(st->ccall_aperture_after[2]));
            fprintf(stderr,
                    "    aperture-publish slow=%llu cross-page=%llu privilege=%llu "
                    "eligible-fallback=%llu direct=%llu other-landing=%llu\n",
                    static_cast<unsigned long long>(st->ccall_aperture_publish[0]),
                    static_cast<unsigned long long>(st->ccall_aperture_publish[1]),
                    static_cast<unsigned long long>(st->ccall_aperture_publish[2]),
                    static_cast<unsigned long long>(st->ccall_aperture_publish[3]),
                    static_cast<unsigned long long>(st->ccall_aperture_publish[4]),
                    static_cast<unsigned long long>(st->ccall_aperture_publish[5]));
            fprintf(stderr,
                    "    eligible-fallback stage withheld=%llu callback-rejected=%llu "
                    "published-still-fallback=%llu\n",
                    static_cast<unsigned long long>(st->ccall_aperture_fallback_stage[0]),
                    static_cast<unsigned long long>(st->ccall_aperture_fallback_stage[1]),
                    static_cast<unsigned long long>(st->ccall_aperture_fallback_stage[2]));
        static constexpr const char *mem_family[4] = {
            "cached-read", "cached-write", "direct-read", "direct-write"
        };
        static constexpr const char *seg_name[6] = {"ES", "CS", "SS", "DS", "FS", "GS"};
        fprintf(stderr, "  memory-helper runtime shape:\n");
        for (u32 family = 0; family < 4; family++) {
            u64 total = 0;
            for (u32 seg = 0; seg < 6; seg++) total += st->ccall_mem_seg[family][seg];
            if (!total) continue;
            fprintf(stderr,
                    "    %-12s total=%llu checked=%llu flat=%llu straddle=%llu "
                    "widths(1/2/4/8)=%llu/%llu/%llu/%llu\n",
                    mem_family[family], static_cast<unsigned long long>(total),
                    static_cast<unsigned long long>(st->ccall_mem_checked[family]),
                    static_cast<unsigned long long>(st->ccall_mem_flat[family]),
                    static_cast<unsigned long long>(st->ccall_mem_straddle[family]),
                    static_cast<unsigned long long>(st->ccall_mem_width[family][0]),
                    static_cast<unsigned long long>(st->ccall_mem_width[family][1]),
                    static_cast<unsigned long long>(st->ccall_mem_width[family][2]),
                    static_cast<unsigned long long>(st->ccall_mem_width[family][3]));
            fprintf(stderr, "      segments:");
            for (u32 seg = 0; seg < 6; seg++)
                if (st->ccall_mem_seg[family][seg])
                    fprintf(stderr, " %s=%llu", seg_name[seg],
                            static_cast<unsigned long long>(st->ccall_mem_seg[family][seg]));
            fprintf(stderr, "\n      linear-top-nibble:");
            for (u32 bin = 0; bin < 16; bin++)
                if (st->ccall_mem_linear_bin[family][bin])
                    fprintf(stderr, " %X=%llu", bin,
                            static_cast<unsigned long long>(
                                st->ccall_mem_linear_bin[family][bin]));
            fputc('\n', stderr);
        }
        struct write_page_item { u64 count; u32 page; };
        std::vector<write_page_item> write_pages;
        for (u32 slot = 0; slot < J::state::ccall_write_page_slots; slot++) {
            const auto &sample = st->ccall_write_pages[slot];
            if (sample.page_tag && sample.count)
                write_pages.push_back({sample.count, sample.page_tag - 1});
        }
        std::sort(write_pages.begin(), write_pages.end(), [](const auto &a, const auto &b) {
            return a.count > b.count;
        });
        fprintf(stderr, "  cached-write linear pages (%zu pages, overflow=%llu; top 32):\n",
                write_pages.size(),
                static_cast<unsigned long long>(st->ccall_write_page_overflow));
        for (size_t n = 0; n < std::min<size_t>(write_pages.size(), 32); n++)
            fprintf(stderr, "    page=%05x count=%llu\n", write_pages[n].page,
                    static_cast<unsigned long long>(write_pages[n].count));
        write_pages.clear();
        for (u32 slot = 0; slot < J::state::ccall_write_page_slots; slot++) {
            const auto &sample = st->ccall_write_phys_pages[slot];
            if (sample.page_tag && sample.count)
                write_pages.push_back({sample.count, sample.page_tag - 1});
        }
        std::sort(write_pages.begin(), write_pages.end(), [](const auto &a, const auto &b) {
            return a.count > b.count;
        });
        fprintf(stderr,
                "  cached-write physical pages (%zu pages, overflow=%llu unresolved=%llu "
                "non-RAM=%llu; top 32):\n",
                write_pages.size(),
                static_cast<unsigned long long>(st->ccall_write_phys_page_overflow),
                static_cast<unsigned long long>(st->ccall_write_phys_unresolved),
                static_cast<unsigned long long>(st->ccall_write_phys_nonram));
        for (size_t n = 0; n < std::min<size_t>(write_pages.size(), 32); n++)
            fprintf(stderr, "    page=%05x count=%llu\n", write_pages[n].page,
                    static_cast<unsigned long long>(write_pages[n].count));
        if (st->x87_spill_slots)
            fprintf(stderr, "  x87 spill slots      %12llu  %10.2f/frame\n",
                    static_cast<unsigned long long>(st->x87_spill_slots),
                    static_cast<f64>(st->x87_spill_slots) / helper_frames);

        struct site_item { u64 count; uintptr_t pc; u32 kind; };
        std::vector<site_item> sites;
        sites.reserve(4096);
        for (u32 slot = 0; slot < J::state::ccall_site_slots; slot++) {
            const auto &sample = st->ccall_sites[slot];
            if (sample.pc && sample.count)
                sites.push_back({sample.count, sample.pc, sample.kind});
        }
        std::sort(sites.begin(), sites.end(), [](const auto &a, const auto &b) {
            return a.count > b.count;
        });
        fprintf(stderr,
                "generated-to-C call-site histogram (%zu sites, overflow=%llu; top 256):\n",
                sites.size(), static_cast<unsigned long long>(st->ccall_site_overflow));
        u64 site_shown = 0;
        const size_t site_limit = std::min<size_t>(sites.size(), 256);
        for (size_t n = 0; n < site_limit; n++) {
            const auto &site = sites[n];
            site_shown += site.count;
            fprintf(stderr, "  pc=%016llx %-20s %12llu  cumulative=%6.2f%%\n",
                    static_cast<unsigned long long>(site.pc), helper_name[site.kind],
                    static_cast<unsigned long long>(site.count),
                    helper_total ? 100.0 * static_cast<f64>(site_shown) /
                                       static_cast<f64>(helper_total) : 0.0);
        }

        struct profile_item { u64 count; u32 key; };
        std::vector<profile_item> items;
        for (u32 key = 0; key < J::state::ccall_exec_keys; key++)
            if (st->ccall_exec[key]) items.push_back({st->ccall_exec[key], key});
        std::sort(items.begin(), items.end(), [](const auto &a, const auto &b) {
            return a.count > b.count;
        });
        fprintf(stderr, "C-trampoline execution histogram (%zu exact-cell forms):\n", items.size());
        for (const auto &item : items) {
            const u32 family = item.key / 256u, modrm = item.key & 0xFFu;
            fprintf(stderr, "  %s%02x modrm=%02x count=%llu\n",
                    family >= 256 ? "0F" : "", family & 0xFFu, modrm,
                    static_cast<unsigned long long>(item.count));
        }
        fprintf(stderr, "0F FF hypercall execution histogram:");
        for (u32 fn = 0; fn < 256; fn++)
            if (st->hypercall_exec[fn])
                fprintf(stderr, " fn%02x=%llu", fn,
                        static_cast<unsigned long long>(st->hypercall_exec[fn]));
        fputc('\n', stderr);
        fprintf(stderr, "string-trampoline breakdown:\n");
        for (u32 sop = 0; sop < 10; sop++)
            for (u32 rep = 0; rep < 3; rep++)
                for (u32 os32 = 0; os32 < 2; os32++)
                    for (u32 as32 = 0; as32 < 2; as32++) {
                        const u32 skey = (((sop * 3 + rep) * 2 + os32) * 2 + as32);
                        if (!st->string_exec[skey]) continue;
                        const u32 op = sop < 4 ? 0xA4 + sop : 0xAA + sop - 4;
                        fprintf(stderr, "  %02x rep=%s os=%u as=%u count=%llu\n", op,
                                rep == 1 ? "F2" : rep == 2 ? "F3" : "none",
                                os32 ? 32 : 16, as32 ? 32 : 16,
                                static_cast<unsigned long long>(st->string_exec[skey]));
                    }
        fprintf(stderr, "x87-fast execution histogram:");
        for (u32 kind = 0; kind < 256; kind++)
            if (st->x87fast_exec[kind])
                fprintf(stderr, " kind%u=%llu", kind,
                        static_cast<unsigned long long>(st->x87fast_exec[kind]));
        fputc('\n', stderr);
        fprintf(stderr, "x87-fast kind/rf execution histogram:");
        for (u32 kind = 0; kind < 256; kind++)
            for (u32 rf = 0; rf < 8; rf++)
                if (st->x87fast_rf_exec[kind * 8 + rf])
                    fprintf(stderr, " kind%u/rf%u=%llu", kind, rf,
                            static_cast<unsigned long long>(
                                st->x87fast_rf_exec[kind * 8 + rf]));
        fputc('\n', stderr);
        static constexpr const char *x87_fallback_name[8] = {
            "none", "block-not-inline", "cw-dirty", "kind-unsupported",
            "inline-rejected", "wide-known", "wide-unknown", "wide-direct",
        };
        fprintf(stderr, "x87-fast MIR-fallback execution histogram:");
        for (u32 reason = 0; reason < std::size(x87_fallback_name); reason++)
            if (st->x87fast_fallback_exec[reason])
                fprintf(stderr, " %s=%llu", x87_fallback_name[reason],
                        static_cast<unsigned long long>(
                            st->x87fast_fallback_exec[reason]));
        fputc('\n', stderr);
        fprintf(stderr, "x87-fast MIR-fallback kind cross-tab:");
        for (u32 reason = 0; reason < std::size(x87_fallback_name); reason++)
            for (u32 kind = 0; kind < 256; kind++)
                if (st->x87fast_reason_kind_exec[reason * 256 + kind])
                    fprintf(stderr, " %s/kind%u=%llu", x87_fallback_name[reason], kind,
                            static_cast<unsigned long long>(
                                st->x87fast_reason_kind_exec[reason * 256 + kind]));
        fputc('\n', stderr);
#endif
    }
#endif
}

#endif
} // namespace X86
