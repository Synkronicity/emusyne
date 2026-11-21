#pragma once

#include <atomic>
#include <cstdio>

#include "helpers/int.h"
#include "helpers/dc_diag.h"
#include "helpers/emu_rdtsc.h"

namespace SH4 {

#ifndef SH4_BAKE_AUDIT
#define SH4_BAKE_AUDIT 0
#endif

#if SH4_BAKE_AUDIT
// x86_64 (4K) vs Apple Silicon (16K) host pages.
struct sh4_bake_audit_t {
    u8 st[3][4096]{};
    static constexpr u32 SHIFT[3] = {12, 14, 16};
    u64 stores{}, faults[3]{}, lit_clean[3]{}, lit_broken[3]{}, lit_pre[3]{};
    u64 lit_sites{}, hot_blocks{};
    void protect_range(u32 off, u32 span) {
        for (i32 i = 0; i < 3; i++)
            for (u32 g = (off & 0xFF'FFFF) >> SHIFT[i], ge = ((off + span - 1) & 0xFF'FFFF) >> SHIFT[i]; g <= ge; g++)
                if (!st[i][g]) st[i][g] = 1;
    }

    [[gnu::always_inline]] inline void on_store(u32 off) {
        stores++;
        for (i32 i = 0; i < 3; i++) {
            u32 g = (off & 0xFF'FFFF) >> SHIFT[i];
            if (st[i][g] == 1) {
                st[i][g] = 2;
                faults[i]++;
            }
        }
    }

    [[gnu::always_inline]] inline void on_lit_exec(u32 off) {
        for (i32 i = 0; i < 3; i++) {
            u32 g = (off & 0xFF'FFFF) >> SHIFT[i];
            if (st[i][g] == 1) lit_clean[i]++;
            else if (st[i][g] == 2) lit_broken[i]++;
            else lit_pre[i]++;
        }
    }

    void report() const {
        fprintf(stderr, "\n[bake-audit] hot_blocks=%llu lit_sites=%llu ram_stores=%llu\n",
                (unsigned long long)hot_blocks, (unsigned long long)lit_sites, (unsigned long long)stores);
        static const char *nm[3] = {"4K", "16K", "64K"};
        for (i32 i = 0; i < 3; i++) {
            u64 c = lit_clean[i], b = lit_broken[i];
            u32 np = 0, nb = 0;
            for (u32 g = 0; g < (0x0100'0000u >> SHIFT[i]); g++) {
                np += st[i][g] == 1;
                nb += st[i][g] == 2;
            }
            fprintf(stderr, "[bake-audit] %-3s: lit-exec clean=%llu broken=%llu prewarm=%llu -> bakeable %.2f%% | faults=%llu | pages protected=%u broken=%u\n",
                    nm[i], (unsigned long long)c, (unsigned long long)b, (unsigned long long)lit_pre[i],
                    (c + b) ? 100.0 * c / (c + b) : 0.0, (unsigned long long)faults[i], np, nb);
        }
    }

    ~sh4_bake_audit_t() { report(); }
};
inline sh4_bake_audit_t g_bake_audit;
#endif

#ifndef SH4_MMU_LIT_AUDIT
#define SH4_MMU_LIT_AUDIT 0
#endif
#if SH4_MMU_LIT_AUDIT
struct sh4_mmu_lit_audit_t {
    u64 sites{}, same1k{}, samepage{}, crosspage{};
    void report() const {
        u64 beyond1k = samepage - same1k;
        fprintf(stderr, "\n[mmu-lit-audit] literal sites=%llu  same-1K (JIT bakes)=%llu (%.1f%%)  same-page but >1K (CI-only, JIT misses)=%llu (%.1f%%)  cross-page (neither can bake)=%llu (%.1f%%)\n",
                (unsigned long long)sites, (unsigned long long)same1k, sites ? 100.0 * same1k / sites : 0,
                (unsigned long long)beyond1k, sites ? 100.0 * beyond1k / sites : 0,
                (unsigned long long)crosspage, sites ? 100.0 * crosspage / sites : 0);
    }

    ~sh4_mmu_lit_audit_t() { report(); }
};
inline sh4_mmu_lit_audit_t g_mmu_lit_audit;
#endif

#if SH4_HARDLINK_AUDIT
struct sh4_hl_audit_t {
    u64 exits[3]{}, static_edge[3]{}, hit[3]{};
    void report() const {
        static const char *nm[3] = {"?", "uncond", "cond"};
        u64 te = exits[1] + exits[2], th = hit[1] + hit[2];
        for (i32 k = 1; k <= 2; k++) {
            u64 e = exits[k];
            if (!e) continue;
            fprintf(stderr, "[hl-audit] %-6s exits=%lluM  static-edge=%.1f%%  target-JIT'd (hit ceiling)=%.1f%%\n",
                nm[k], (unsigned long long)(e / 1000000), 100.0 * static_edge[k] / e, 100.0 * hit[k] / e);
        }
        if (te) fprintf(stderr, "[hl-audit] TOTAL static-terminal exits=%lluM  overall hit ceiling=%.1f%%  (uncond=%.0f%% of exits, cond=%.0f%%)\n",
            (unsigned long long)(te / 1000000), 100.0 * th / te, 100.0 * exits[1] / te, 100.0 * exits[2] / te);
    }

    ~sh4_hl_audit_t() { report(); }
};
inline sh4_hl_audit_t g_hl_audit;
#endif

#ifndef SH4_RPIN_AUDIT
#define SH4_RPIN_AUDIT 0
#endif
#if SH4_RPIN_AUDIT
inline u64 g_rpin_audit[4];
#endif

#ifndef SH4_REFINE_STATS
#define SH4_REFINE_STATS 0
#endif
#if SH4_REFINE_STATS
struct sh4_refine_stats_t {
    u64 exit_static{}, exit_static_page{}, exit_cond{}, exit_cond_page{}, exit_rts{}, exit_indirect{}, exit_rte{},
        exit_cut1k{}, exit_cap{}, exit_fall{};
    u64 exit_cond_taken{}, exit_cond_back{}, exit_cond_delayed{}, exit_cond_delayed_taken{};
    u64 acc_window{}, acc_window_cf{}, acc_fastmem{}, acc_fastmem_cf{}, acc_dem_ram{}, acc_dem_bus{}, acc_xlate{},
        acc_xlate_hit{};
    u64 spill_regs{}, spill_t{}, fault_pc{};
    u64 sleep_native{}, sleep_ci{};
    u64 ras_call{}, ras_ret{}, ras_top{}, ras_deep{}, ras_miss{};
    u32 ras[16]{}, ras_sp{};
    u64 rgn_internal{}, rgn_external{};
    std::atomic<u64> compiled{}, compiled_demoted{}, compiled_mmu{}, rgn_compiled{}, rgn_segs{};
};
inline sh4_refine_stats_t g_refine;
void sh4_refine_ras(u32 kind, u32 value);
void sh4_refine_report();
#endif

#if SH4_FPX_AUDIT
struct sh4_fpx_audit_t {
    u64 edges{}, edges_fpin{}, carry_edges{}, carry_regs{}, in_regs{}, fp_blocks_run{};
    u64 carry_hist[17]{};
    u64 carry_reg[16]{};
    void report() const {
        if (!edges) return;
        fprintf(stderr, "[fpx-audit] edges=%lluM  blocks-with-FP-live-in=%.1f%%  edges-carrying-FP=%.2f%%  "
                        "carried-regs/edge=%.3f (mean over all edges)  live-in-regs/edge=%.2f\n",
                (unsigned long long)(edges / 1000000), 100.0 * edges_fpin / edges, 100.0 * carry_edges / edges,
                (f64)carry_regs / edges, (f64)in_regs / edges);
        fprintf(stderr, "[fpx-audit] carried-count histogram (edges):");
        for (i32 k = 1; k <= 16; k++) if (carry_hist[k]) fprintf(stderr, " %d:%.2f%%", k, 100.0 * carry_hist[k] / edges);
        fprintf(stderr, "\n[fpx-audit] per-FR carry (%% of edges):");
        for (i32 r = 0; r < 16; r++) if (carry_reg[r]) fprintf(stderr, " FR%d:%.2f", r, 100.0 * carry_reg[r] / edges);
        fprintf(stderr, "\n");
    }

    ~sh4_fpx_audit_t() { report(); }
};
inline sh4_fpx_audit_t g_fpx_audit;
// SZ=1 FMOVs with an odd reg designator address the back bank (XD).
inline void sh4_fpx_scan_op(u16 op, u8 slice, u32 &rd, u32 &wr) {
    if ((op & 0xF000) != 0xF000) return;
    bool pr = slice & 1, sz = (slice >> 1) & 1;
    u32 n = (op >> 8) & 0xF, m = (op >> 4) & 0xF, l4 = op & 0xF;
    auto one = [](u32 r) { return 1u << r; };
    auto pair = [](u32 r) { return 3u << (r & ~1u); };
    auto arith = [&](u32 r) { return pr ? pair(r) : one(r); };
    auto movw = [&](u32 r) { return sz ? ((r & 1) ? 0u : pair(r)) : one(r); }; // odd+SZ = XD (back bank)
    switch (l4) {
    case 0x0: case 0x1: case 0x2: case 0x3: rd |= arith(n) | arith(m); wr |= arith(n); return; // FADD/FSUB/FMUL/FDIV
    case 0x4: case 0x5: rd |= arith(n) | arith(m); return; // FCMP
    case 0x6: case 0x8: case 0x9: wr |= movw(n); return; // FMOV loads
    case 0x7: case 0xA: case 0xB: rd |= movw(m); return; // FMOV stores
    case 0xC: rd |= movw(m); wr |= movw(n); return; // FMOV reg,reg
    case 0xE: rd |= one(0) | one(m) | one(n); wr |= one(n); return; // FMAC
    case 0xD:
        switch ((op >> 4) & 0xF) {
        case 0x0: wr |= one(n); return; // FSTS FPUL,FRn
        case 0x1: rd |= one(n); return; // FLDS FRn,FPUL
        case 0x2: wr |= arith(n); return; // FLOAT
        case 0x3: rd |= arith(n); return; // FTRC
        case 0x4: case 0x5: case 0x6: rd |= arith(n); wr |= arith(n); return; // FNEG/FABS/FSQRT
        case 0x7: rd |= one(n); wr |= one(n); return; // FSRRA
        case 0x8: case 0x9: wr |= one(n); return; // FLDI0/FLDI1
        case 0xA: wr |= pair(n); return; // FCNVSD FPUL,DRn
        case 0xB: rd |= pair(n); return; // FCNVDS DRn,FPUL
        case 0xE: { u32 fn = n & 0xC, fm = (n & 3) << 2; rd |= (0xFu << fm) | (0xFu << fn); wr |= one(fn + 3); return; } // FIPR
        case 0xF:
            if ((n & 3) == 1) { // FTRV: XMTRX = back bank
                u32 fv = n & 0xC;
                rd |= 0xFu << fv;
                wr |= 0xFu << fv;
                return;
            }
            if (!(n & 1)) { // FSCA FPUL,DRn
                wr |= pair(n);
                return;
            }
            return; // FRCHG/FSCHG/etc.
        default: return;
        }
    default: return;
    }
}
#endif

#if DC_SH4_PROF
inline unsigned long long g_sh4p_ici = 0, g_sh4p_sq = 0, g_sh4p_ici_n = 0, g_sh4p_sq_n = 0, g_sh4p_t0 = 0;
inline unsigned long long g_sh4p_refill = 0, g_sh4p_refill_n = 0;
struct sh4prof_scope { unsigned long long *a, t0;
    explicit sh4prof_scope(unsigned long long *x) : a(x), t0(emu_rdtsc()) {}
    ~sh4prof_scope() { *a += emu_rdtsc() - t0; } };
#endif

#if DC_FLATCHK
inline unsigned long long g_flat_sz[4] = {0, 0, 0, 0};
inline unsigned long long g_flat_blk_total = 0, g_flat_blk_unsafe = 0;
struct flatchk_dump { ~flatchk_dump() {
    unsigned long long a = g_flat_sz[0] + g_flat_sz[1] + g_flat_sz[2] + g_flat_sz[3];
    if (!a) a = 1;
    fprintf(stderr, "[flatchk] ACCESSES by page size: 1KB=%.2f%% 4KB=%.2f%% 64KB=%.2f%% 1MB=%.2f%%  (n=%llu)\n",
            100.0 * g_flat_sz[0] / a, 100.0 * g_flat_sz[1] / a, 100.0 * g_flat_sz[2] / a, 100.0 * g_flat_sz[3] / a, a);
    unsigned long long b = g_flat_blk_total ? g_flat_blk_total : 1;
    fprintf(stderr, "[flatchk] BLOCKS (hot/compiled): %llu total, %llu touched a 1KB page = %.2f%% big-page-unsafe\n",
            g_flat_blk_total, g_flat_blk_unsafe, 100.0 * g_flat_blk_unsafe / b); } };
inline flatchk_dump g_flatchk_dump;
#endif

} // namespace SH4
