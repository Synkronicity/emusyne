#include <cstring>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <unordered_set>

#include "helpers/debugger/debugger.h"
#include "helpers/dc_diag.h"
#include "sh4.h"
#include "jit/compiler.h"
#include "interpreter/decode.h"
#include "fsca.h"
#include "debug_log.h"
#include "tmu.h"
#include "interrupts.h"

// TTB is the per-process page-table root, ASID the 8-bit tag WinCE recycles.
#if DC_PTCOUNT
namespace {
struct ptcfg_tracker {
    std::unordered_set<u32> asids, ttbs;
    std::unordered_set<u64> pairs;
    std::unordered_set<u64> content;
    unsigned long long content_samples = 0;
    unsigned long long szhist[4] = {0, 0, 0, 0}; // SZ: 1KB/4KB/64KB/1MB
    unsigned long long switches = 0, last_print = 0;
    void note(u32 asid, u32 ttb) {
        switches++;
        asids.insert(asid);
        ttbs.insert(ttb);
        pairs.insert((static_cast<u64>(asid) << 32) | ttb);
        if (switches - last_print >= 1000) {
            last_print = switches;
            fprintf(stderr, "[ptcfg] events=%llu distinct: asid=%zu ttb=%zu (asid,ttb)=%zu content=%zu/%llu\n",
                    switches, asids.size(), ttbs.size(), pairs.size(), content.size(), content_samples);
        }
    }

    void note_content(u64 h) {
        content_samples++;
        content.insert(h);
    }

    void note_sz(u32 sz) { szhist[sz & 3]++; }
    ~ptcfg_tracker() {
        unsigned long long tot = szhist[0] + szhist[1] + szhist[2] + szhist[3];
        if (!tot) tot = 1;
        fprintf(stderr, "[ptcfg FINAL] events=%llu distinct: asid=%zu ttb=%zu (asid,ttb)=%zu | page-table content: %zu distinct states over %llu samples\n",
                switches, asids.size(), ttbs.size(), pairs.size(), content.size(), content_samples);
        fprintf(stderr, "[ptsize] PTE page-size mix (last-epoch walks): 1KB=%.1f%% 4KB=%.1f%% 64KB=%.1f%% 1MB=%.1f%%  (n=%llu PTEs)\n",
                100.0 * szhist[0] / tot, 100.0 * szhist[1] / tot, 100.0 * szhist[2] / tot, 100.0 * szhist[3] / tot, tot); }
};
ptcfg_tracker g_ptcfg;
}
#endif

#include "helpers/multisize_memaccess.h"
#include "helpers/test_env.h"




#define SH_DISA_P_ARGS "\ncyc:%05d  %08x %s   ", *trace.cycles, regs.PC, disassembled[decoded_index][opcode]


#define CLOCK_DIVIDER 1
#define TIMER_MULTIPLIER (8)
namespace SH4 {



#ifdef DC_DIAG_JIT
struct bus_hist_t {
    struct { u32 addr; u64 n; } slot[4096];
    u64 region[256];
    void note(u32 addr) {
        region[(addr >> 24) & 0xFF]++;
        auto &e = slot[(addr >> 2) & 4095];
        if (e.addr == addr) {
            e.n++;
            return;
        }
        if (!e.n) {
            e.addr = addr;
            e.n = 1;
            return;
        }
        if (!--e.n) e.addr = addr;
    }

    void report(const char *tag) {
        fprintf(stderr, "[bus-hist %s] regions:", tag);
        for (u32 r = 0; r < 256; r++) if (region[r]) fprintf(stderr, " %02x=%llu", r, (unsigned long long)region[r]);
        fprintf(stderr, "\n[bus-hist %s] top:", tag);
        for (i32 k = 0; k < 12; k++) {
            u64 best = 0;
            u32 bi = 0;
            for (u32 i = 0; i < 4096; i++) if (slot[i].n > best) {
                best = slot[i].n;
                bi = i;
            }
            if (!best) break;
            fprintf(stderr, " %08x=%llu", slot[bi].addr, (unsigned long long)best);
            slot[bi].n = 0;
        }
        fprintf(stderr, "\n");
    }
};
inline bus_hist_t g_bus_hist_r, g_bus_hist_w;
inline u64 g_pref_dest[256];
#endif
#include "jit/runtime.inc"
void REGS::SR_set(u32 val) {
    val &= 0x700083F3;
    u32 old_RB = SR.RB;

    SR.u = val;
    if (SR.MD) {
        if (old_RB != SR.RB) {
            swap_register_banks();
        }
    }
    else {
        if (SR.RB)
        {
            SR.RB = 0;
        }
        if (old_RB)
            swap_register_banks();
    }

}

u32 REGS::SR_get() {
    return SR.u;
}

void REGS::FPSCR_update(u32 old_RM, u32 old_DN)
{
    // 0=nearest, 1=zero, 2 & 3 = reserved

#if BUILD_COMPILER == COMPILER_VC
        if (FPSCR.RM == 1)
            _controlfp(_RC_CHOP, _MCW_RC);
        else
            _controlfp(_RC_NEAR, _MCW_RC);

        if (FPSCR.DN) //denormals are considered 0
            _controlfp(_DN_FLUSH, _MCW_DN);
        else
            _controlfp(_DN_SAVE, _MCW_DN);
#else

        #if HOST_CPU==CPU_X86 || HOST_CPU==CPU_X64

            u32 temp = 0x1f80; //no flush to zero && round to nearest

            if (FPSCR.RM == 1) //if round to 0 , set the flag
                temp |= (3 << 13);

            if (FPSCR.DN) //denormals are considered 0
                temp |= (1 << 15);
            asm("ldmxcsr %0" : : "m"(temp));
    #elif HOST_CPU==CPU_ARM
        static const u32 x = 0x04086060;
        u32 y = 0x02000000;
        if (FPSCR.RM == 1) //if round to 0 , set the flag
            y |= 3 << 22;

        if (FPSCR.DN)
            y |= 1 << 24;


        i32 raa;

        asm volatile
            (
                "fmrx   %0, fpscr   \n\t"
                "and    %0, %0, %1  \n\t"
                "orr    %0, %0, %2  \n\t"
                "fmxr   fpscr, %0   \n\t"
                : "=r"(raa)
                : "r"(x), "r"(y)
            );
    #elif HOST_CPU == CPU_ARM64
        static const unsigned long off_mask = 0x04080000;
        unsigned long on_mask = 0x02000000; // DN=1 Any operation involving one or more NaNs returns the Default NaN

        if (FPSCR.RM == 1) // if round to 0, set the flag
            on_mask |= 3 << 22;

        if (FPSCR.DN)
            on_mask |= 1 << 24; // flush denormalized numbers to zero

        unsigned long fpcr_tmp;
        asm volatile
            (
                "mrs    %0, fpcr     \n\t"
                "and    %0, %0, %1   \n\t"
                "orr    %0, %0, %2   \n\t"
                "msr    fpcr, %0     \n\t"
                : "=&r"(fpcr_tmp)
                : "r"(off_mask), "r"(on_mask)
            );
    #else
        #if !defined(TARGET_EMSCRIPTEN)
            printf("SetFloatStatusReg: Unsupported platform\n");
        #endif
    #endif
#endif
}


u32 REGS::FPSCR_get() const
{
    return FPSCR.u;
}

void REGS::FPSCR_bankswitch()
{
    memcpy(&fb[2], &fb[0], 64);
    memcpy(&fb[0], &fb[1], 64);
    memcpy(&fb[1], &fb[2], 64);
}

void REGS::FPSCR_set(u32 val) {
    if (FPSCR.FR != ((val >> 21) & 1)) {
        FPSCR_bankswitch();
    }
    u32 old_RM = FPSCR.RM;
    u32 old_DN = FPSCR.DN;
    FPSCR.u = val;
    FPSCR_update(old_RM, old_DN);
}

#include "diagnostics/trace.inc"
core::core(scheduler_t *scheduler_in, u64 *timer_cycles_in) :
    tmu(this, timer_cycles_in),
    dmac(this),
    scheduler(scheduler_in)
    {
    trace.my_cycles = 0;
    trace.ok = false;
    trace.cycles = &trace.my_cycles;
    pp_last_m = pp_last_n = -1;
    do_sh4_decode();
    init_interrupt_struct(interrupt_sources, interrupt_map);
    interrupt_highest_priority = 0;
    reset();
}

void core::set_async_workers(i32 n) {
    if (!async_jit.running() && async_ctxs.empty()) return;
    bool was_running = async_jit.running();
    async_jit.stop();
    for (void *c : async_ctxs) {
        auto *m = static_cast<sh4_mir *>(c);
        m->finish();
        delete m;
    }
    async_ctxs.clear();
    if (was_running) jit_full_flush();
}

#if SH4_REFINE_STATS
void sh4_refine_ras(u32 kind, u32 value) {
    auto &g = g_refine;
    if (kind == 0) {
        g.ras_call++;
        g.ras[g.ras_sp & 15] = value;
        g.ras_sp++;
        return;
    }
    g.ras_ret++;
    const u32 depth = g.ras_sp < 16 ? g.ras_sp : 16;
    for (u32 d = 0; d < depth; d++)
        if (g.ras[(g.ras_sp - 1 - d) & 15] == value) {
            if (d == 0) g.ras_top++;
            else g.ras_deep++;
            g.ras_sp -= d + 1;
            return;
        }
    g.ras_miss++;
}

void sh4_refine_report() {
    const auto &g = g_refine;
    const auto pct = [](u64 a, u64 b) { return b ? 100.0 * static_cast<f64>(a) / static_cast<f64>(b) : 0.0; };
    const u64 exits = g.exit_static + g.exit_cond + g.exit_rts + g.exit_indirect + g.exit_rte + g.exit_cut1k + g.exit_cap + g.exit_fall;
    fprintf(stderr, "[refine] compiled=%llu (demoted %llu, mmu %llu) | regions=%llu (%.2f segments each): internal edges %llu, exits %llu\n",
            (unsigned long long)g.compiled.load(), (unsigned long long)g.compiled_demoted.load(), (unsigned long long)g.compiled_mmu.load(),
            (unsigned long long)g.rgn_compiled.load(), g.rgn_compiled.load() ? (f64)g.rgn_segs.load() / (f64)g.rgn_compiled.load() : 0.0,
            (unsigned long long)g.rgn_internal, (unsigned long long)g.rgn_external);
    fprintf(stderr, "[refine] exits=%llu: static %.1f%% (in-page %.1f%%) cond %.1f%% (in-page %.1f%%) rts %.1f%% indirect %.1f%% "
                    "rte %.1f%% cut1k %.1f%% cap %.1f%% fall %.1f%%\n", (unsigned long long)exits,
            pct(g.exit_static, exits), pct(g.exit_static_page, exits), pct(g.exit_cond, exits), pct(g.exit_cond_page, exits),
            pct(g.exit_rts, exits), pct(g.exit_indirect, exits), pct(g.exit_rte, exits), pct(g.exit_cut1k, exits),
            pct(g.exit_cap, exits), pct(g.exit_fall, exits));
    const u64 cond_plain = g.exit_cond - g.exit_cond_delayed;
    fprintf(stderr, "[refine] cond: plain BT/BF %llu (taken %.1f%%, backward in-page target %.1f%%) | BT/S BF/S %llu (taken %.1f%%)\n",
            (unsigned long long)cond_plain, pct(g.exit_cond_taken, cond_plain), pct(g.exit_cond_back, cond_plain),
            (unsigned long long)g.exit_cond_delayed, pct(g.exit_cond_delayed_taken, g.exit_cond_delayed));
    const u64 acc = g.acc_window + g.acc_window_cf + g.acc_fastmem + g.acc_fastmem_cf + g.acc_dem_ram + g.acc_dem_bus;
    fprintf(stderr, "[refine] accesses=%llu (window and xlate: loads+stores; fastmem and demoted arms: loads): window %.1f%% (+cf %.1f%%) fastmem %.1f%% (+cf %.1f%%) demoted-ram %.1f%% demoted-bus %.1f%% "
                    "| xlate probes %llu (inline hits %.1f%%)\n", (unsigned long long)acc,
            pct(g.acc_window, acc), pct(g.acc_window_cf, acc), pct(g.acc_fastmem, acc), pct(g.acc_fastmem_cf, acc),
            pct(g.acc_dem_ram, acc), pct(g.acc_dem_bus, acc), (unsigned long long)g.acc_xlate, pct(g.acc_xlate_hit, g.acc_xlate));
    fprintf(stderr, "[refine] mmu spills: regs=%llu T=%llu fault-pc=%llu (per window access %.2f)\n",
            (unsigned long long)g.spill_regs, (unsigned long long)g.spill_t, (unsigned long long)g.fault_pc,
            g.acc_window + g.acc_window_cf ? static_cast<f64>(g.spill_regs + g.spill_t + g.fault_pc) /
                static_cast<f64>(g.acc_window + g.acc_window_cf) : 0.0);
    fprintf(stderr, "[refine] sleep: native=%llu ci=%llu | ras: calls=%llu rets=%llu top %.1f%% deep %.1f%% miss %.1f%%\n",
            (unsigned long long)g.sleep_native, (unsigned long long)g.sleep_ci, (unsigned long long)g.ras_call,
            (unsigned long long)g.ras_ret, pct(g.ras_top, g.ras_ret), pct(g.ras_deep, g.ras_ret), pct(g.ras_miss, g.ras_ret));
}
#endif
core::~core() {
#if SH4_REFINE_STATS
    sh4_refine_report();
#endif
#ifdef DC_DIAG_JIT
    g_bus_hist_r.report("rd");
    g_bus_hist_w.report("wr");
    {
        fprintf(stderr, "[pref-dest]");
        for (u32 r = 0; r < 256; r++) if (g_pref_dest[r]) fprintf(stderr, " %02x=%llu", r, (unsigned long long)g_pref_dest[r]);
        fprintf(stderr, "\n");
    }
    {
        u64 nulls = dbg_link_notready + dbg_link_nonram + dbg_link_mmu + dbg_link_fd;
        u64 ev_ends = dbg_native_dispatch > nulls ? dbg_native_dispatch - nulls : 0;
        u64 trans = dbg_drv_fast + dbg_hardlink_hits + dbg_link_calls;
        fprintf(stderr, "[burst] bursts=%llu | transitions=%llu (hardlink=%llu drv-fast=%llu link_resolve=%llu of which C-fast=%llu)\n",
              (unsigned long long)dbg_native_dispatch, (unsigned long long)trans,
              (unsigned long long)dbg_hardlink_hits, (unsigned long long)dbg_drv_fast,
              (unsigned long long)dbg_link_calls, (unsigned long long)dbg_link_fast);
        fprintf(stderr, "[burst] ends: event=%llu notready=%llu nonram=%llu mmu=%llu fd=%llu | blocks/burst=%.1f\n",
              (unsigned long long)ev_ends, (unsigned long long)dbg_link_notready, (unsigned long long)dbg_link_nonram,
              (unsigned long long)dbg_link_mmu, (unsigned long long)dbg_link_fd,
              dbg_native_dispatch ? (f64)(trans + dbg_native_dispatch) / (f64)dbg_native_dispatch : 0.0);
        extern u64 g_dbg_sqrt_f, g_dbg_sqrt_d;
        fprintf(stderr, "[burst] C call-outs: bus_r=%llu bus_w=%llu xl=%llu sqrtf=%llu sqrtd=%llu frchg=%llu fschg=%llu ldsfpscr=%llu ldcsr=%llu rte=%llu ldtlb=%llu pref=%llu\n",
              (unsigned long long)dbg_bus_r, (unsigned long long)dbg_bus_w, (unsigned long long)(dbg_xl_r + dbg_xl_w),
              (unsigned long long)g_dbg_sqrt_f, (unsigned long long)g_dbg_sqrt_d,
              (unsigned long long)dbg_tramp[TRAMP_FRCHG], (unsigned long long)dbg_tramp[TRAMP_FSCHG],
              (unsigned long long)dbg_tramp[TRAMP_LDSFPSCR], (unsigned long long)dbg_tramp[TRAMP_LDCSR],
              (unsigned long long)dbg_tramp[TRAMP_RTE], (unsigned long long)dbg_tramp[TRAMP_LDTLB],
              (unsigned long long)dbg_tramp[TRAMP_PREF]);
    }
#endif
#if DC_CF_VERIFY
    if (g_cf_mismatch) fprintf(stderr, "[cf-verify] const-fold address MISMATCHES=%llu last: op=%04x blk=%08x\n",
                               (unsigned long long)g_cf_mismatch, g_cf_mm_op, g_cf_mm_blk);
#endif
#if SH4_RPIN_AUDIT
    {
        u64 saved = g_rpin_audit[0], blocks = g_rpin_audit[1], exc = g_rpin_audit[2], entries = g_rpin_audit[3];
        u64 xl = dbg_xl_r + dbg_xl_w;
        long long net = static_cast<long long>(saved) - 14ll * static_cast<long long>(entries)
                      - 7ll * static_cast<long long>(xl) - 14ll * static_cast<long long>(exc);
        fprintf(stderr, "[rpin-audit] saved_ops=%llu native_blocks=%llu (%.2f/blk) | entries=%llu xl_calls=%llu exc_in_native=%llu\n",
              (unsigned long long)saved, (unsigned long long)blocks, blocks ? (f64)saved / (f64)blocks : 0.0,
              (unsigned long long)entries, (unsigned long long)xl, (unsigned long long)exc);
        fprintf(stderr, "[rpin-audit] best-case net = saved - 14*entries - 7*xl - 14*exc = %lld mem-ops (positive = regpin would pay)\n", net);
    }
#endif
#if DC_JIT_STATS
    if (jit_hardlink) fprintf(stderr, "[hardlink] detect=%llu fills=%llu TOTAL fast-path hits=%llu\n", (unsigned long long)dbg_hl_detect, (unsigned long long)dbg_hl_fill, (unsigned long long)dbg_hardlink_hits);
    if (jit_bakelink) fprintf(stderr, "[bakelink] mode=%u baked=%llu requeues=%llu\n", jit_bakelink,
        (unsigned long long)dbg_bake_baked, (unsigned long long)dbg_bake_requeue);
#if SH4_VAMAP
    if (vamap_on)
        fprintf(stderr, "[vamap] driver-leg hits=%llu | residual C resolves=%llu\n",
                (unsigned long long)dbg_vamap_hit, (unsigned long long)dbg_link_calls);
#endif
#endif
#if SH4_VAMAP
    free(vamap);
    vamap = nullptr;
#endif
    async_jit.stop();
    for (void *c : async_ctxs) {
        auto *m = static_cast<sh4_mir *>(c);
        m->finish();
        delete m;
    }
    async_ctxs.clear();
}

void REGS::swap_register_banks()
{
    for (u32 i = 0; i < 8; i++) {
        u32 t = R[i];
        R[i] = R_[i];
        R_[i] = t;
    }
}


void core::reset()
{
    tmu.reset();
    dmac.reset();
    regs.VBR = 0;
    regs.PC = 0xA0000000;
    regs.GBR = 0x8c000000;
    regs.FPSCR_set(0x00004001);
    regs.SR_set((regs.SR_get() & 0b11110011) | 0b01110000000000000000000011110000);
    set_FRQCR(8);
    update_decode_slice();
    build_end_class_table();
    drop_block_cache();
    for (auto &e : utlb) e = {};
    for (auto &e : itlb) e = {};
    block_abort = false;
}

#include "memory/onchip_io.inc"
#include "memory/wince_tlb.inc"
void core::setup_tracing(jsm_debug_read_trace &rt, u64 *trace_cycles_in)
{
    trace.ok = true;
    jsm_copy_read_trace(&read_trace, &rt);
    trace.cycles = trace_cycles_in;
}

void core::set_FRQCR(u32 val) {
    regs.CPG_FRQCR = val;
}

}
