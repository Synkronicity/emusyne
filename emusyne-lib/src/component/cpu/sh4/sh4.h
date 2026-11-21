#pragma once

#include <cassert>
#include <cmath>
#include <chrono>
#include <deque>
#include <new>
#include <vector>
#include <cstdlib>
#include <atomic>
#include "helpers/emu_rdtsc.h"

#ifndef DC_LOCKSTEP_DIAG
#define DC_LOCKSTEP_DIAG 0
#endif

#if (defined(__aarch64__) || defined(__x86_64__)) && !defined(_WIN32)
#define SH4_CI_WIN_OK 1
#include <csetjmp>
#include <csignal>
#define SH4_CI_JMPBUF sigjmp_buf
#define SH4_CI_SETJMP(b) sigsetjmp((b), 0)
#define SH4_CI_LONGJMP(b) siglongjmp((b), 1)
#elif defined(__x86_64__) && defined(_WIN32)
#define SH4_CI_WIN_OK 1
#include <csetjmp>
#define SH4_CI_JMPBUF jmp_buf
#define SH4_CI_SETJMP(b) setjmp(b)
#define SH4_CI_LONGJMP(b) longjmp((b), 1)
#else
#define SH4_CI_WIN_OK 0
#endif

#include "helpers/int.h"
#include "helpers/debug.h"
#include "helpers/dc_diag.h"
#include "helpers/scheduler.h"
#include "helpers/emu_rdtsc.h"
#include "diagnostics/profiler.h"
#include "sh4_timing.h"
#include "helpers/debugger/debuggerdefs.h"
#include "helpers/debugger/debugger.h"
#include "helpers/elf_helpers.h"
#include "sh4_debugger.h"

#include "fsca.h"
#include "tmu.h"
#include "sh4_dmac.h"
#include "interpreter/decode.h"
#include "jit/async.h"

#ifndef DC_WINCE_DBGMSG
#define DC_WINCE_DBGMSG 0
#endif


#include "registers.h"
#include "cached/block.h"

namespace SH4 {
struct memaccess_t {
    void *ptr{};
    u64 (*read)(void *, u32 addr, u8 sz, bool *success){};
    void (*write)(void *, u32 addr, u8 sz, u64 val, bool *success){};
};


#define SH4I_NUM 27

enum IRQ_SOURCES {
    IRQ_nmi = 0,
    IRQ_irl,
    IRQ_hitachi_udi,
    IRQ_gpio_gpioi,
    IRQ_dmac_dmte0,
    IRQ_dmac_dmte1,
    IRQ_dmac_dmte2,
    IRQ_dmac_dmte3,
    IRQ_dmac_dmae,
    IRQ_tmu0_tuni0,
    IRQ_tmu1_tuni1,
    IRQ_tmu2_tuni2,
    IRQ_tmu2_ticpi2,
    IRQ_rtc_ati,
    IRQ_rtc_pri,
    IRQ_rtc_cui,
    IRQ_sci1_eri,
    IRQ_sci1_rxi,
    IRQ_sci1_txi,
    IRQ_sci1_tei,
    IRQ_scif_eri,
    IRQ_scif_rxi,
    IRQ_scif_bri,
    IRQ_scif_txi,
    IRQ_wdt_iti,
    IRQ_ref_rcmi,
    IRQ_ref_rovi
};

static constexpr char IRQ_NAMES[27][50] = {
    "00 NMI", "01 IRL", "02 Hitachi UDI", "03 GPIO GPIOI", "04 DMAC dmte0", "05 DMAC dmte1", "06 DMAC dmte2",
    "07 DMAC dmte3", "08 DMAC dmae", "09 TMU0 tuni0", "10 TMU1 tuni1", "11 TMU2 tuni2", "12 TMU2 ticpi2",
    "13 RTC ati", "14 RTC pri", "15 RTC cui", "16 SCI1 eri", "17 SCI1 rxi", "18 SCI1 txi",
    "19 SCI1 tei", "20 SCIF eri", "21 SCIF rxi", "22 SCIF bri", "23 SCIF txi", "24 WDT iti",
    "25 REF rcmi", "26 REF rovi"
};

struct IRQ_SOURCE {
    IRQ_SOURCES source{};
    u32 priority{};
    u32 sub_priority{};
    u32 raised{};
    u32 intevt{};
};

struct ins_t;

#define SH4_CACHED_CAP 256

[[gnu::always_inline]] static inline void sh4_ram_wr(void *ram, u32 off, const void *src, u32 len) {
    memcpy(static_cast<u8 *>(ram) + off, src, len);
}

[[gnu::always_inline]] static inline void sh4_ram_rd(void *dst, const void *ram, u32 off, u32 len) {
    memcpy(dst, static_cast<const u8 *>(ram) + off, len);
}

#ifndef SH4_JIT_HOT
#define SH4_JIT_HOT 4
#endif
#ifndef SH4_BAKE_CAP
#define SH4_BAKE_CAP 8
#endif


#ifndef SH4_BAKE_AUDIT
#define SH4_BAKE_AUDIT 0
#endif

#ifndef SH4_VAMAP
#define SH4_VAMAP 1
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
            if (st[i][g] == 1) { st[i][g] = 2; faults[i]++; }
        }
    }

    [[gnu::always_inline]] inline void on_lit_exec(u32 off) {
        for (i32 i = 0; i < 3; i++) {
            u32 g = (off & 0xFF'FFFF) >> SHIFT[i];
            if (st[i][g] == 1) lit_clean[i]++; else if (st[i][g] == 2) lit_broken[i]++; else lit_pre[i]++;
        }
    }

    void report() const {
        fprintf(stderr, "\n[bake-audit] hot_blocks=%llu lit_sites=%llu ram_stores=%llu\n",
                (unsigned long long)hot_blocks, (unsigned long long)lit_sites, (unsigned long long)stores);
        static const char *nm[3] = {"4K", "16K", "64K"};
        for (i32 i = 0; i < 3; i++) {
            u64 c = lit_clean[i], b = lit_broken[i];
            u32 np = 0, nb = 0;
            for (u32 g = 0; g < (0x0100'0000u >> SHIFT[i]); g++) { np += st[i][g] == 1; nb += st[i][g] == 2; }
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
        for (i32 k = 1; k <= 2; k++) { u64 e = exits[k]; if (!e) continue;
            fprintf(stderr, "[hl-audit] %-6s exits=%lluM  static-edge=%.1f%%  target-JIT'd (hit ceiling)=%.1f%%\n",
                nm[k], (unsigned long long)(e / 1000000), 100.0 * static_edge[k] / e, 100.0 * hit[k] / e); }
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
            if ((n & 3) == 1) { u32 fv = n & 0xC; rd |= 0xFu << fv; wr |= 0xFu << fv; return; } // FTRV: XMTRX = back bank
            if (!(n & 1)) { wr |= pair(n); return; } // FSCA FPUL,DRn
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
    unsigned long long a = g_flat_sz[0] + g_flat_sz[1] + g_flat_sz[2] + g_flat_sz[3]; if (!a) a = 1;
    fprintf(stderr, "[flatchk] ACCESSES by page size: 1KB=%.2f%% 4KB=%.2f%% 64KB=%.2f%% 1MB=%.2f%%  (n=%llu)\n",
            100.0 * g_flat_sz[0] / a, 100.0 * g_flat_sz[1] / a, 100.0 * g_flat_sz[2] / a, 100.0 * g_flat_sz[3] / a, a);
    unsigned long long b = g_flat_blk_total ? g_flat_blk_total : 1;
    fprintf(stderr, "[flatchk] BLOCKS (hot/compiled): %llu total, %llu touched a 1KB page = %.2f%% big-page-unsafe\n",
            g_flat_blk_total, g_flat_blk_unsafe, 100.0 * g_flat_blk_unsafe / b); } };
inline flatchk_dump g_flatchk_dump;
#endif

struct core {
    explicit core(scheduler_t *scheduler_in, u64 *timer_cycles_in);
    void reset();
    void setup_tracing(jsm_debug_read_trace &rt, u64 *trace_cycles_in);
    REGS regs{};

    u32 cable_type{1};
    bool disc_supports_vga{true}; // from IP.BIN byte 0x3D

    i32 pp_last_m{};
    i32 pp_last_n{};
    u8 SQ[2][32]{};
    u8 OC[8 * 1024]{};
    u32 sq_remap[64]{};
    u32 utlb_vpn[64]{};

    bool mmu_on{};
    u32 wince_tlb_hack{};
    static constexpr u32 wince_tlb_data = 2, wince_tlb_instr = 4;
    static constexpr u32 wince_tlb_refill_cycles = 160; // cold-cache cost of the real WinCE page-table-walk handler, ~35-40 ins + ~6 PTE reads
    bool block_abort{};
    bool mmu_reset_pending{};
    u64 mmu_xlat_count{}, mmu_miss_count{}, mmu_prot_count{}, mmu_ipw_count{}, mmu_iaderr_count{};
    u64 mmu_xlat_i_count{}, mmu_xlat_d_count{};
    u64 mmu_xlat_rcc{}, mmu_xlat_link{};
    void set_mmu_enabled(bool want) {
        if (mmu_on == want) return;
        if (want) ensure_mmu_decode();
        mmu_on = want;
        update_decode_slice();
        drop_block_cache();
    }

    void enable_mmu_runtime() {
        if (mmu_on) return;
        ensure_mmu_decode();
        mmu_on = true;
        tlb_bump_epoch();
        update_decode_slice();
        mmu_reset_pending = true;
        jit_regpin = 0;
    }

    [[gnu::always_inline]] bool mmu_needed_at_fetch(u32 va) const {
        return __builtin_expect(!mmu_on && regs.MMUCR.at, 0)
            && ((va < 0x8000'0000u) || ((va & 0xE000'0000u) == 0xC000'0000u));
    }

    [[gnu::always_inline]] bool xlate_data_needed(u32 va) const {
        return regs.MMUCR.at && ((va < 0x8000'0000u) || ((va & 0xE000'0000u) == 0xC000'0000u));
    }
    struct utlb_entry { // vpn/ppn are the PTEH/PTEL field values.
        u32 vpn{}, ppn{}, asid{};
        u8 sz{}, pr{}, v{}, sh{}, d{}, c{}, wt{};
    } utlb[64]{};
    // SH4 has a separate 4-entry ITLB for instruction fetches. Fetches hit the ITLB; on ITLB miss
    // the UTLB is searched, advancing URC, and the entry recorded in the ITLB. The ITLB persists
    // across UTLB replacement, so a hot code page isn't evicted by data-access UTLB churn. Replaced
    // via MMUCR.LRUI pseudo-LRU; flushed on MMUCR.TI.
    utlb_entry itlb[4]{};
    void itlb_invalidate_vpn(u32 vpn) { for (auto &e : itlb) if (e.v && e.vpn == vpn) e.v = 0; }
    void utlb_load_ldtlb();

    struct dxlate_t { u32 tag; u32 asid; i32 delta; u32 epoch; u8 pr; u8 sh; u8 st; };
    static constexpr u32 IXLATE_N = 256;
    dxlate_t ixlate[IXLATE_N]{};
    u32 tlb_epoch{1};
    [[gnu::always_inline]] void tlb_bump_epoch() { tlb_epoch++;
#if DC_LOCKSTEP_DIAG
        if (tlb_diag) fprintf(tlb_diag, "B f ep=%u pc=%08x cyc=%llu\n", tlb_epoch, regs.PC, (unsigned long long)*tmu.master_cycles);
#endif
        if (mmu_hostmem && mmu_flush_cb) { mmu_flush_cb(); if (mmu_premap) premap_clear(); }
#if DC_BRANCH_STATS
        bst.mmu_epoch++;
#endif
    }

    [[gnu::always_inline]] void tlb_bump_epoch_noflush() { tlb_epoch++;
#if DC_LOCKSTEP_DIAG
        if (tlb_diag) fprintf(tlb_diag, "B n ep=%u pc=%08x cyc=%llu\n", tlb_epoch, regs.PC, (unsigned long long)*tmu.master_cycles);
#endif
#if DC_BRANCH_STATS
        bst.mmu_epoch++;
#endif
    }
    void raise_exception(u32 expevt, u32 vector_offset); // save SPC/SSR/SGR, set EXPEVT, PC=VBR+offset
    [[gnu::noinline]] const utlb_entry *wince_try_fill_utlb(u32 va, u32 kind);
    bool wince_walk_pa(u32 va, u32 &pa_gran, u32 *ptel_out = nullptr);
    template<bool is_write, bool is_instr>
    [[gnu::noinline]] u32 translate_slow(u32 va, u32 faulting_pc);

    [[gnu::noinline]] bool sq_fault_check(u32 va, u32 faulting_pc);

    u32 translate_debug(u32 va) {
        if (!regs.MMUCR.at) return va;
        const bool xlat = (va < 0x8000'0000u) || ((va & 0xE000'0000u) == 0xC000'0000u);
        if (!xlat) return va;
        static const u32 offmask[4] = {0x3FFu, 0xFFFu, 0xFFFFu, 0xFFFFFu};
        const u32 asid = regs.PTEH.asid;
        auto tryone = [&](const utlb_entry &e) -> u32 {
            if (!e.v) return 0;
            const u32 om = offmask[e.sz & 3];
            if ((va & ~om) != ((e.vpn << 10) & ~om)) return 0;
            if (!(e.sh || e.asid == asid || (regs.MMUCR.sv && regs.SR.MD))) return 0;
            u32 pa = ((e.ppn << 10) & ~om) | (va & om);
            return pa ? pa : 1u;
        };
        for (auto &e : itlb) { u32 pa = tryone(e); if (pa) return pa; }
        for (auto &e : utlb) { u32 pa = tryone(e); if (pa) return pa; }
        return 0;
    }

    bool passive_xlate(u32 va, u32 &pa, u32 &offmask) const {
        static const u32 ofm[4] = {0x3FFu, 0xFFFu, 0xFFFFu, 0xFFFFFu};
        const u32 asid = regs.PTEH.asid;
        auto tryone = [&](const utlb_entry &e) -> bool {
            if (!e.v) return false;
            const u32 om = ofm[e.sz & 3];
            if ((va & ~om) != ((e.vpn << 10) & ~om)) return false;
            if (!(e.sh || e.asid == asid || (regs.MMUCR.sv && regs.SR.MD))) return false;
            pa = ((e.ppn << 10) & ~om) | (va & om); offmask = om; return true;
        };
        for (auto &e : itlb) if (tryone(e)) return true;
        for (auto &e : utlb) if (tryone(e)) return true;
        return false;
    }

    struct {
        jsm_string str{100};
        jsm_string str2{100};
        bool ok{};
        u64 *cycles{};
        u64 my_cycles{};

        u32 exception_id{};
        u32 ins_id{};
        u32 irq_id{};
        u32 regread_id{};
        u32 regwrite_id{};
    } trace{};

    jsm_debug_read_trace read_trace{};

    IRQ_SOURCE interrupt_sources[SH4I_NUM]{};
    IRQ_SOURCE *interrupt_map[SH4I_NUM]{};
    u32 interrupt_highest_priority{};
    bool in_instruction{};
    bool halted{};
    bool irq_check_sched{};

    bool cached_mode{};
    sh4_block_store block_store;
    bool jit_enable{};
    void *jit_ctx{};
    bool jit_mmu{};
    bool jit_async{};
    u8 timing_model{1};
    sh4_timing_state interp_tst{};
    u32 interp_tst_pc{};
    u32 clk_inv_q16{65536};
    u64 clk_acc{};
    u64 retired_instr{};
    bool jit_icount{false};
    inline i64 clk_charge(i64 c) {
        if (clk_inv_q16 == 65536u) return c;
        clk_acc += static_cast<u64>(c) * clk_inv_q16;
        i64 out = static_cast<i64>(clk_acc >> 16);
        clk_acc &= 0xFFFFu;
        return out;
    }
    u8 jit_rpin_base{}; // 8 = R8.., the unbanked callee-saved set
    u8 jit_regpin{};
    bool jit_xpage_link{true};
    bool jit_hardlink{true};
#if defined(__aarch64__)
    u8 jit_bakelink{2};
#else
    u8 jit_bakelink{};
#endif
    bool jit_lit_fullpage{true};
    bool hw_fastmem{};
    bool mmio_probe{};
    sh4_async_jit async_jit;
    std::vector<void *> async_ctxs;
    i32 n_async_workers{3};
    static constexpr size_t JIT_FLUSH_CODE_BYTES = 1024u * 1024 * 1024;
    std::atomic<bool> jit_flush_pending{false};
    u64 dbg_jit_flushes{0};
    void jit_full_flush();
    inline void note_compile(void *code_addr, uintptr_t &lo, uintptr_t &hi) {
        dbg_jit_compiles.fetch_add(1, std::memory_order_relaxed);
        uintptr_t a = reinterpret_cast<uintptr_t>(code_addr);
        if (!a) return;
        if (!lo || a < lo) lo = a;
        if (a > hi) hi = a;
        if (hi - lo >= JIT_FLUSH_CODE_BYTES) jit_flush_pending.store(true, std::memory_order_relaxed);
    }
    bool jit_no_fastmem{};
    struct jit_wrec { u32 addr; u64 val; u8 sz; u32 pc; u64 cyc; u32 mmucr; };
    std::vector<jit_wrec> *jit_wcap{};
    std::vector<jit_wrec> *jit_rcap{};
    FILE *tlb_diag{};
    bool tlb_diag_disp{};
    bool try_run_native(sh4_block_t *bl, u8 slice);
    bool jit_ensure(sh4_block_t *bl, u8 slice);
    bool enqueue_compile(sh4_block_t *bl, u8 slice);
    void *jit_link();
#if SH4_VAMAP
    void *jit_link_inner();
    bool vamap_checked{};
#endif
    void *jit_link_slow(u32 off, u32 va, u8 slice);
    void *ensure_jit();
    void set_async_workers(i32 n);
    void async_compile(const sh4_compile_job &j, i32 wid);
    void drop_block_cache() { if (jit_async) async_jit.drain(); block_store.reset(); susp_list.clear(); cur_block = nullptr;
#if SH4_VAMAP
        if (vamap) memset(vamap, 0, sizeof(vamap_slot) * VAMAP_N);
#endif
    }

    void stop_async_jit() { if (async_jit.running()) async_jit.stop(); }
    ~core();
    u64 dbg_compiles{}, dbg_recompiles{}, dbg_selfcheck{};
#if DC_FD_COUNT
    u64 dbg_fd_windows{}, dbg_fd_traps{}, dbg_fd_interp_ins{};
    u64 dbg_fdg_omit{};
#endif
    u64 dbg_c_first{}, dbg_c_slice{}, dbg_c_hash{}, dbg_c_stub{};
#if DC_PRPIN_STATS
    u64 dbg_prpin_blocks{};
    u64 dbg_prpin_cand{}; // FIPR/FTRV/FSCA/FSRRA, PR=0-only
    u64 dbg_prpin_pinned{};
    u64 dbg_prpin_szblock{};
    u64 dbg_prpin_oddslice{};
    u64 dbg_szsens_blocks{};
    u64 dbg_slicesens_blocks{};
    u64 dbg_szsens_first{};
    u64 dbg_multi_sz_blocks{};
#endif
    u64 dbg_mirror_va{};
#if DC_FD_COUNT
    u64 dbg_fd800{}, dbg_fd800_pcs{}; // FPU-disable 0x800
#endif
    u64 dbg_nullfaults{};
#if DC_HOSTMMU_DIAG
    u64 dbg_hm_demotes{};
    static constexpr i32 DBG_HM_PCN = 512;
    u32 dbg_hm_pc[DBG_HM_PCN]{}; u32 dbg_hm_pccnt[DBG_HM_PCN]{}; u64 dbg_hm_pc_ovf{};
    void dbg_hm_note_pc(u32 pc) {
        u32 h = ((pc * 2654435761u) >> 15) & (DBG_HM_PCN - 1);
        for (i32 i = 0; i < 32; i++) { u32 s = (h + static_cast<u32>(i)) & (DBG_HM_PCN - 1);
            if (dbg_hm_pccnt[s] == 0) { dbg_hm_pc[s] = pc; dbg_hm_pccnt[s] = 1; return; }
            if (dbg_hm_pc[s] == pc) { dbg_hm_pccnt[s]++; return; } }
        dbg_hm_pc_ovf++;
    }

    static inline void histo_note(u32 *keys, u32 *cnts, u32 n, u32 key, u64 &ovf) {
        u32 h = ((key * 2654435761u) >> 12) & (n - 1);
        for (u32 i = 0; i < 32; i++) { u32 s = (h + i) & (n - 1);
            if (cnts[s] == 0) { keys[s] = key; cnts[s] = 1; return; }
            if (keys[s] == key) { cnts[s]++; return; } }
        ovf++;
    }
    static constexpr u32 DBG_BAIL_N = 1024;
    u64 dbg_bail_kind[3][2][2]{};
    u32 dbg_bail_pc[DBG_BAIL_N]{}, dbg_bail_pccnt[DBG_BAIL_N]{}; u64 dbg_bail_pc_ovf{};
    u32 dbg_bail_pg[DBG_BAIL_N]{}, dbg_bail_pgcnt[DBG_BAIL_N]{}; u64 dbg_bail_pg_ovf{};
    void dbg_bail_note(u32 pc, u32 va, u8 kind, u8 rw, u8 native) {
        dbg_bail_kind[kind > 2 ? 0 : kind][rw & 1][native & 1]++;
        histo_note(dbg_bail_pc, dbg_bail_pccnt, DBG_BAIL_N, pc, dbg_bail_pc_ovf);
        histo_note(dbg_bail_pg, dbg_bail_pgcnt, DBG_BAIL_N, va >> 12, dbg_bail_pg_ovf);
    }
#endif
    u8 dbg_vfail{1};
    u64 dbg_cached_ins{}, dbg_native_dispatch{}, dbg_bus_r{}, dbg_bus_w{}, dbg_xl_r{}, dbg_xl_w{};
    u64 dbg_drv_fast{}, dbg_link_calls{}, dbg_link_fast{}, dbg_link_fd{};

#if SH4_VAMAP
    struct vamap_slot { sh4_block_t *blk; u32 va; u32 epoch; u16 asid; u8 slice; u8 sens; };
    static constexpr u32 VAMAP_N = 1u << 20;
    static constexpr u32 VAMAP_MASK = VAMAP_N - 1;
    vamap_slot *vamap{};
    bool vamap_on{false};
    u64 dbg_vamap_hit{};
    void vamap_fill(u32 va, u8 slice, sh4_block_t *bl);
    struct dxl_ent { u32 tag; u32 epoch; i32 delta; u32 pad; };
    dxl_ent dxl_r[256]{}, dxl_w[256]{};
    bool dxl_on{};
    [[gnu::always_inline]] void dxl_fill(dxl_ent *tbl, u32 va, u32 pa) {
        if (__builtin_expect(!dxl_on, 1)) return;
        // SR.MD (bit 30)
        tbl[(va >> 10) & 255] = {((va >> 10) & 0x3F'FFFFu) | (static_cast<u32>(regs.PTEH.asid) << 22)
                                  | (regs.SR.u & 0x4000'0000u), tlb_epoch, static_cast<i32>(pa - va), 0};
    }
#endif
    enum { TRAMP_FRCHG, TRAMP_FSCHG, TRAMP_LDSFPSCR, TRAMP_LDCSR, TRAMP_LDTLB, TRAMP_PREF, TRAMP_SQRT_F, TRAMP_SQRT_D, TRAMP_RTE, TRAMP_N };
    u64 dbg_tramp[TRAMP_N]{};
    u64 dbg_link_nonram{}, dbg_link_notready{}, dbg_link_mmu{};
#if DC_DIAG
    u64 dbg_sq_writes{}, dbg_sq_flushes{};
#endif
#if DC_HOSTMMU_DIAG
    u64 dbg_pref_calls{};
#endif
#if DC_DIAG || DC_HOSTMMU_DIAG
    u64 dbg_wince_tlb_fill{}, dbg_wince_tlb_data_fill{}, dbg_wince_tlb_instr_fill{};
    u64 dbg_wince_tlb_fail{}, dbg_wince_tlb_cycles{};
#endif

#if DC_BRANCH_STATS
    struct branch_stats {
        u64 cond_taken = 0, cond_nottaken = 0;
        u64 bra = 0, bsr = 0, jmp = 0, jsr = 0, rts = 0, rte = 0, braf = 0, bsrf = 0;
        u64 static_run_hist[65] = {}; u32 cur_static_run = 0;
        u64 bra_run_hist[65] = {}; u32 cur_bra_run = 0;
        u32 ras[4096] = {}; u32 ras_sp = 0, ras_max = 0;
        u64 ras_push = 0, ras_pop = 0, ras_hit_top = 0, ras_hit_deep = 0, ras_miss = 0, ras_underflow = 0, ras_overflow = 0, ras_deepsteps = 0;
        u64 jsr_rtsnop = 0;
        u64 mmu_ldtlb = 0, mmu_pgsz[4] = {};
        u8 mmu_asid[256] = {};
        u64 mmu_epoch = 0;
        u64 mmu_asid_switch = 0;
    } bst;
    void bst_mmu(u8 sz, u8 asid) { bst.mmu_ldtlb++; bst.mmu_pgsz[sz & 3]++; bst.mmu_asid[asid] = 1; }
    static inline u32 bst_h(u32 r) { return r > 64 ? 64 : r; }
    void bst_break_static() { bst.static_run_hist[bst_h(bst.cur_static_run)]++; bst.cur_static_run = 0;
                              bst.bra_run_hist[bst_h(bst.cur_bra_run)]++; bst.cur_bra_run = 0; }

    void bst_static(bool is_bra) { bst.cur_static_run++; if (is_bra) bst.cur_bra_run++; else { bst.bra_run_hist[bst_h(bst.cur_bra_run)]++; bst.cur_bra_run = 0; } }
    void bst_push(u32 ret) { bst.ras_push++; if (bst.ras_sp < 4096) { bst.ras[bst.ras_sp++] = ret; if (bst.ras_sp > bst.ras_max) bst.ras_max = bst.ras_sp; } else bst.ras_overflow++; }
    void bst_ret(u32 target) { bst.ras_pop++;
        if (bst.ras_sp == 0) { bst.ras_underflow++; return; }
        for (u32 d = 0; d < bst.ras_sp && d < 64; d++) { if (bst.ras[bst.ras_sp - 1 - d] == target) {
            if (d == 0) bst.ras_hit_top++; else { bst.ras_hit_deep++; bst.ras_deepsteps += d; }
            bst.ras_sp -= (d + 1); return; } }
        bst.ras_miss++; bst.ras_sp--;
    }

    void bst_jsr_rtsnop(u32 target) { u32 pa = target & 0x1FFF'FFFF;
        if (static_cast<u32>(pa - 0x0C00'0000u) < 0x0200'0000u) { const u16 *p = reinterpret_cast<const u16 *>(ram_at(pa));
            if (p[0] == 0x000B && p[1] == 0x0009) bst.jsr_rtsnop++; } }

    void dump_branch_stats() {
        auto &b = bst; u64 total = b.cond_taken + b.cond_nottaken + b.bra + b.bsr + b.jmp + b.jsr + b.rts + b.rte + b.braf + b.bsrf;
        if (!total) return;
        u64 cond = b.cond_taken + b.cond_nottaken, suncond = b.bra + b.bsr, dyn = b.jmp + b.jsr + b.rts + b.rte + b.braf + b.bsrf;
        fprintf(stderr, "\n[branch-stats] total=%lluM  cond=%.1f%% (T %.0f%%/NT %.0f%%)  static-uncond=%.1f%% (bra %llu bsr %llu)  dynamic=%.1f%%\n",
            (unsigned long long)(total / 1000000), 100.0 * cond / total, 100.0 * b.cond_taken / (cond ? cond : 1), 100.0 * b.cond_nottaken / (cond ? cond : 1),
            100.0 * suncond / total, (unsigned long long)b.bra, (unsigned long long)b.bsr, 100.0 * dyn / total);
        fprintf(stderr, "[branch-stats]   dyn breakdown: jmp=%llu jsr=%llu rts=%llu rte=%llu braf=%llu bsrf=%llu  | jsr->RTS;NOP=%llu (%.1f%% of jsr)\n",
            (unsigned long long)b.jmp, (unsigned long long)b.jsr, (unsigned long long)b.rts, (unsigned long long)b.rte, (unsigned long long)b.braf, (unsigned long long)b.bsrf,
            (unsigned long long)b.jsr_rtsnop, b.jsr ? 100.0 * b.jsr_rtsnop / b.jsr : 0.0);
        u64 srt = 0; for (u32 i = 0; i < 65; i++) srt += b.static_run_hist[i];
        fprintf(stderr, "[branch-stats]   static-reach run length (consec static-target branches before a dynamic wall), %%<=N: ");
        for (u32 n : {0u, 1u, 2u, 3u, 4u, 7u, 15u, 31u, 64u}) { u64 a = 0; for (u32 i = 0; i <= n && i < 65; i++) a += b.static_run_hist[i]; fprintf(stderr, "<=%u:%.0f%% ", n, srt ? 100.0 * a / srt : 0); }
        fprintf(stderr, "  (mean run interrupted by dyn every ~%.1f branches)\n", srt ? static_cast<f64>(cond + suncond) / dyn : 0.0);
        u64 rp = b.ras_pop ? b.ras_pop : 1;
        fprintf(stderr, "[branch-stats]   RAS: push=%llu pop=%llu  hit-top=%.1f%% hit-deep=%.1f%% miss=%.1f%% underflow=%.1f%%  maxdepth=%u avg-deep-search=%.2f\n",
            (unsigned long long)b.ras_push, (unsigned long long)b.ras_pop, 100.0 * b.ras_hit_top / rp, 100.0 * b.ras_hit_deep / rp, 100.0 * b.ras_miss / rp, 100.0 * b.ras_underflow / rp,
            b.ras_max, b.ras_hit_deep ? static_cast<f64>(b.ras_deepsteps) / b.ras_hit_deep : 0.0);
        if (b.mmu_ldtlb) { u32 nasid = 0; for (u32 i = 0; i < 256; i++) nasid += b.mmu_asid[i]; u64 m = b.mmu_ldtlb;
            fprintf(stderr, "[branch-stats]   MMU: utlb-loads=%llu  pagesize 1KB=%.1f%% 4KB=%.1f%% 64KB=%.1f%% 1MB=%.1f%%  distinct-ASIDs=%u  tlb-invalidations(epoch-bumps)=%llu\n",
                (unsigned long long)m, 100.0 * b.mmu_pgsz[0] / m, 100.0 * b.mmu_pgsz[1] / m, 100.0 * b.mmu_pgsz[2] / m, 100.0 * b.mmu_pgsz[3] / m, nasid, (unsigned long long)b.mmu_epoch);
            fprintf(stderr, "[branch-stats]   MMU: ASID-switches=%llu (host-map flush points if flush-on-switch)\n", (unsigned long long)b.mmu_asid_switch); }
        fprintf(stderr, "[branch-stats]   MMU faults: guest-TLB-miss=%llu prot=%llu ipw=%llu\n",
            (unsigned long long)mmu_miss_count, (unsigned long long)mmu_prot_count, (unsigned long long)mmu_ipw_count);
    }
#endif
#if DC_DIAG || DC_PRPIN_STATS
    u64 dbg_ldcsr_count{}, dbg_ldtlb_count{}, dbg_rte_count{}, dbg_fsqrt_count{}, dbg_fsqrtdr_count{},
        dbg_ldsfpscr_count{}, dbg_frchg_count{}, dbg_fschg_count{};
#endif
    std::atomic<u64> dbg_jit_compiles{0};
    u64 dbg_jit_compile_ns{0};
    u64 st_native_disp{}, st_cached_disp{};
    u64 st_enq{};
    u64 st_ran_pending{};

    inline u32 block_hash(u32 off, u32 byte_span) const;
    inline bool block_smc_dirty(sh4_block_t *bl, u32 off);
    u64 dbg_ici_count{};
#if DC_SUBSYS_TIMING
    u64 dbg_drain_calls{}, dbg_drain_ns{};
#endif
    inline void timed_drain();
    u32 ici_gen{1};
    u64 dbg_hardlink_hits{};
#if DC_JIT_STATS
    u64 dbg_hl_detect{}, dbg_hl_fill{};
#endif
    [[gnu::always_inline]] static inline void unlink_in_edges(sh4_block_t *b);
#if DC_JIT_STATS
    u64 dbg_bake_baked{}, dbg_bake_requeue{};
#endif
    [[gnu::cold]] void bake_note_flush();
    [[gnu::cold]] void bake_requeue(sh4_block_t *cb);
    [[gnu::cold]] void unlink_all_edges();
    // every guest SR write that can set FD: LDC SR / LDC.L @Rm+,SR / RTE; exception entry only ORs
    // MD/RB/BL and reset clears FD.
    [[gnu::always_inline]] inline void sr_write(u32 val) {
        u32 old_fd = regs.SR.FD;
        regs.SR_set(val);
#if DC_FD_COUNT
        if (__builtin_expect(!old_fd && regs.SR.FD, 0)) dbg_fd_windows++;
#endif
        if (__builtin_expect(!mmu_on && !old_fd && regs.SR.FD, 0)) { unlink_all_edges(); bake_note_flush(); }
    }
    [[gnu::always_inline]] inline void fill_edge(sh4_block_t *cb, sh4_block_t *s, u32 va);
    [[gnu::always_inline]] static inline void bake_prof_record(sh4_block_t *bl, u32 xva);
    struct sh4_bake_req { sh4_block_t *blk[2]{}; void *fi[2]{}; u32 va[2]{}; u32 gen[2]{}; u8 want{}; };
    inline u8 detect_static_edges(u32 pc, u32 start_off, u32 byte_span, u32 va_out[2]);
    sh4_block_t *resolve_bake_target(u32 va, u8 slice, u32 src_pc, u32 src_off, u32 ofm);
    u8 fd_guard_omit(sh4_block_t *bl, u32 pc);
    void bake_plan(sh4_block_t *bl, u32 pc, u8 slice, sh4_bake_req &q);
    void plan_region(sh4_block_t *bl, u32 pc, u8 slice, sh4_region_plan &rp);
    u32 region_hash(u32 start_off, const u32 *seg, u32 nseg) const;
    u32 region_hash(const sh4_block_t *bl) const;
    bool region_overlaps(const sh4_block_t *bl, u32 off, u32 len) const;
    u8 jit_regions{};
    bool jit_regions_checked{};
    u16 jit_hot_n{SH4_JIT_HOT};
    bool jit_hot_checked{};
    std::vector<sh4_block_t *> susp_list;
    void susp_register(sh4_block_t *bl) { if (!bl->on_susp) { bl->on_susp = 1; susp_list.push_back(bl); } }
    u64 dbg_ici_scanned{};
    void ic_invalidate_blocks();
    [[gnu::always_inline]] inline bool verify_gen(sh4_block_t *bl, u32 off);
    void invalidate_code_range(u32 off, u32 len);
    inline void dma_wrote_code(u32 off, u32 len);
    void note_fastmem_fault();
    [[gnu::cold]] void fastmem_mark_block();
    u8 end_class[65536]{};
    u8 slice_sens[65536]{};
    u8 sz_sens[65536]{};
    bool fp_pr_pin{true};
    void accumulate_slice_sens(const ins_t (*tbl)[65536]);
    u8 needs_pc[65536]{};
    u32 cur_base_pc{};

    sh4_block_t *cur_block{};
#if SH4_HARDLINK_AUDIT
    sh4_block_t *hl_prev{};
#endif
#if SH4_FPX_AUDIT
    sh4_block_t *fpx_prev{};
#endif
    bool ici_break_sched{};
    static void sch_ici_break(void *bound_ptr, u64 key, u64 current_clock, u32 jitter);
    [[gnu::noinline]] sh4_block_t *link_slow(u32 off, u8 slice);
    [[gnu::always_inline]] inline sh4_block_t *link_fast(u32 off, u8 slice);
    TMU tmu;
    DMAC dmac;
    void trace_format(ins_t *ins);

    void *mptr{};
    u8 *ram_base{};
    bool test_bus{};
    u16 decode_cap{SH4_CACHED_CAP};
    [[gnu::always_inline]] inline u8 *ram_at(u32 off) const {
        off &= 0x00FF'FFFFu;
        return static_cast<u8 *>(ram_base) + off;
    }
    u8 *fastmem_base{};
    void *mmu_win_base{};
    void *mmu_bail_target{};
    u32 mmu_fault_pc{};
    bool mmu_hostmem{};
    bool mmu_premap{};
    struct premap_ent { u32 pva; u32 ppn; u32 pgb; u8 rw; u8 used; };
    static constexpr u32 PREMAP_HASH = 1u << 12;
    premap_ent premap_tbl[PREMAP_HASH]{};
    void premap_clear() { for (auto &e : premap_tbl) e.used = 0; }
    bool ci_hostmem{true};
    bool ci_win{};
    bool in_native{};
    u32 mmu_ds_branch_pc{};
#if SH4_CI_WIN_OK
    SH4_CI_JMPBUF ci_jmp;
#endif
    template<u8 sz> [[gnu::always_inline]] inline u64 win_read(u32 va);
    template<u8 sz> [[gnu::always_inline]] inline void win_write(u32 va, u64 val);
    void (*mmu_map)(u32 va, u32 pa, u8 pr, u32 pgbytes){};
    void (*mmu_flush_cb)(){};
    void (*mmu_unmap_cb)(u32 va, u32 bytes){};
    void *(*mmu_asid_cb)(u32 asid){};
    bool codeprot_on{}, codeprot_checked{};
    u8 (*codeprot_protect_cb)(u32 off, u32 span){};
    bool (*codeprot_write_cb)(u32 off){};
    bool codeprot_try(sh4_block_t *bl);
    u32 mmu_max_pgbytes{0x1000};
    void win_unmap(u32 va, u32 bytes) { if (mmu_hostmem && mmu_unmap_cb) mmu_unmap_cb(va, bytes); }
    template<typename E> void win_unmap_entry(const E &e) {
        static const u32 om4[4] = {0x3FFu, 0xFFFu, 0xFFFFu, 0xFFFFFu};
        u32 m = om4[e.sz & 3]; win_unmap((e.vpn << 10) & ~m, m + 1);
    }
    void (*mmu_relayout)(void *ctx){};
    void *mmu_relayout_ctx{};
    i32 jit_mmu_fault(u32 va, u8 sz, bool is_write, u64 &val);
    void win_premap_entry(const utlb_entry &e);
    void (*sq_flush[2])(void *mptr, u32 naddr, const u8 *sq){};
    bool sq_flush_phys_enable{};
    bool (*sq_flush_phys)(void *mptr, u32 naddr, const u8 *sq){};
    void (*sq_select)(void *mptr, u8 sq, u32 qacr){};
    u8 (*bake_state_fn)(u32 ram_off){};
    void (*bake_protect_fn)(u32 ram_off){};
    bool (*bake_flush_fn)(){};
    ins_t *decoded_slice[2][2]{};
    static bool is_fpu_opcode(u32 op) {
        if ((op >> 12) == 0xF) return true;
        u32 m = op & 0xF0FF;
        return m == 0x005A || m == 0x006A
            || m == 0x405A || m == 0x406A
            || m == 0x4056 || m == 0x4066
            || m == 0x4052 || m == 0x4062;
    }
    u32 (*fetch_ins)(void *ptr, u32 addr){};
    u64 (*read8)(void *ptr, u32 addr){};
    u64 (*read16)(void *ptr, u32 addr){};
    u64 (*read32)(void *ptr, u32 addr){};
    u64 (*read64)(void *ptr, u32 addr){};
    void (*write8)(void *, u32 addr, u64 val){};
    void (*write16)(void *, u32 addr, u64 val){};
    void (*write32)(void *, u32 addr, u64 val){};
    void (*write64)(void *, u32 addr, u64 val){};
    u32 (*fetch_ins_debug)(void *ptr, u32 addr){};
    u64 (*read8_debug)(void *ptr, u32 addr){};
    u64 (*read16_debug)(void *ptr, u32 addr){};
    u64 (*read32_debug)(void *ptr, u32 addr){};
    u64 (*read64_debug)(void *ptr, u32 addr){};
    void (*write8_debug)(void *, u32 addr, u64 val){};
    void (*write16_debug)(void *, u32 addr, u64 val){};
    void (*write32_debug)(void *, u32 addr, u64 val){};
    void (*write64_debug)(void *, u32 addr, u64 val){};

    jsm_string console{5000};

    scheduler_t *scheduler{};
    breakpoints_t *bp{};
    template<bool do_debug>
    void run_cycles(i32);

    void run_cycles_cached(i32 howmany);
    template<bool icount> void run_cycles_cached_as(i32 howmany);
    void step_one() { fetch_and_exec<false>(false); }
    void build_end_class_table();

    void set_IRL(u32 level);
    void select_debug_handlers(bool do_debug);
    void (core::*interrupt_handler)(){&core::interrupt<false>};
    void interrupt_pend(IRQ_SOURCES source, u32 onoff);
    void irq_recheck();
    static void sch_check_irq(void *bound_ptr, u64 key, u64 current_clock, u32 jitter);
    u64 ma_read(u32 addr, u8 sz, bool *success);
    void ma_write(u32 addr, u8 sz, u64 val, bool *success);
    void give_memaccess(memaccess_t *to);

    u64 jit_bus_read(u32 addr, u8 sz) {
        switch (sz) { case 1: return mem_read<1, false>(addr); case 2: return mem_read<2, false>(addr);
                      case 4: return mem_read<4, false>(addr); default: return mem_read<8, false>(addr); }
    }

    void jit_bus_write(u32 addr, u8 sz, u64 val) {
        switch (sz) { case 1: mem_write<1, false, false>(addr, val); break; case 2: mem_write<2, false, false>(addr, val); break;
                      case 4: mem_write<4, false, false>(addr, val); break; default: mem_write<8, false, false>(addr, val); break; }
    }

    void jit_ldtlb() { utlb_load_ldtlb(); update_sq_remap(regs.PTEH.vpn, regs.PTEL.ppn); }

    DBG_START
        console_view *console{};
        DBG_LOG_VIEW_SIMPLE
    DBG_END


private:
    template<u8 sz, bool do_debug>
    [[gnu::noinline]] u64 mem_read_slow(u32 addr);

    template<u8 sz, bool do_debug>
    [[gnu::always_inline]] inline u64 mem_read(u32 addr);

    template<u8 sz, bool do_debug>
    [[gnu::noinline]] void mem_write_slow(u32 addr, u64 val);

    template<u8 sz, bool do_debug, bool cached>
    [[gnu::always_inline]] inline void mem_write(u32 addr, u64 val);

    void console_add(u32 val, u8 sz);
    void set_QACR(u32 num, u32 val);
    void update_sq_remap(u32 vpn, u32 ppn);
    void lycoder_print(u32 opcode);
    void pprint(ins_t *ins, bool last_traces);
    void exec_interrupt();
    void IRQ_set_highest_priority();
public:
    void update_decode_slice() {
        u32 i = (regs.FPSCR.SZ << 1) | regs.FPSCR.PR;
        auto(*D)[2][4][65536] = mmu_on ? decoded_mmu : decoded;
        decoded_slice[0][0] = D[0][0][i];
        decoded_slice[0][1] = D[0][1][i];
        decoded_slice[1][0] = D[1][0][i];
        decoded_slice[1][1] = D[1][1][i];
    }
private:
    template<bool do_debug>
    void fetch_and_exec(bool is_delay_slot);
    template<bool do_debug> void interrupt();
    void sort_interrupts();
    void IPR_update();
    void do_sh4_decode();
    template<bool MMU> void decode_fill();
public:
    void set_hw_undef_map(bool on);
private:
    void ensure_mmu_decode();
    void set_FRQCR(u32 val);
    void compile_block(sh4_block_t *bl, u32 off, u8 slice);
    template<bool icount> void execute_block(sh4_block_t *bl);
    SH4_PRESERVE_NONE static void ins_BLOCKEND(core *cpu, ins_t *ins);

#include "interpreter/opcode_declarations.inc"
};
} // namespace SH4

#include "cached/lifecycle.h"
#include "memory/access.h"
#include "memory/mmu.h"
#include "interpreter/execute.h"

#ifndef SH4_NOIMPL
#include "interpreter/opcodes.h"
#include "cached/execute.h"
#endif
