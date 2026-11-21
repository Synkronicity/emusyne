#include <chrono>
#include <cstdio>

#include "dc_bus.h"

#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS
namespace DREAMCAST::AICA { extern u64 g_aica_arm_ins; }
#endif

namespace DREAMCAST {

#if DC_DUMPRAM || DC_HASHLOG || DC_HASHCHK
void core::log_frame_ram()
{
#if DC_DUMPRAM
    {
        static u64 fr = 0;
        if (fr == static_cast<u64>(DC_DUMPRAM)) {
            FILE *f = fopen("dc_ramdump.bin", "wb");
            if (f) {
                const u8 *rb = static_cast<const u8 *>(cpu.ram_base);
                fwrite(rb, 1, 0x1000000u, f);
                fclose(f);
                fprintf(stderr, "[dumpram] wrote 16MB logical RAM at frame %llu\n", (unsigned long long)fr);
            }
        }
        fr++;
    }
#endif
#if DC_HASHLOG || DC_HASHCHK
    {
        static FILE *hf = nullptr;
        static bool done = false;
        static u64 frame = 0;
        if (!hf && !done) {
            hf = fopen("dc_hashlog.bin", DC_HASHLOG ? "wb" : "rb");
            if (!hf) done = true;
        }
        if (hf) {
            const u8 *rb = static_cast<const u8 *>(cpu.ram_base);
            u64 h = 1469598103934665603ull;
            for (u32 i = 0; i < 0x1000000u; i++) {
                h ^= rb[i];
                h *= 1099511628211ull;
            }
#if DC_HASHLOG
            fwrite(&h, 8, 1, hf);
#else
            u64 ref = 0;
            if (fread(&ref, 8, 1, hf) != 1) {
                done = true;
                fclose(hf);
                hf = nullptr;
            } else if (ref != h) {
                fprintf(stderr, "[hashchk] *** DIVERGENCE at frame %llu: ref=%016llx got=%016llx\n",
                        (unsigned long long)frame, (unsigned long long)ref, (unsigned long long)h);
                done = true;
                fclose(hf);
                hf = nullptr;
            }
#endif
            frame++;
        }
    }
#endif
}
#endif

#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS
void core::frame_stats(u64 dbg_sh4_before, u64 dbg_arm_before)
{
    u64 sh4_budget = master_cycles - dbg_sh4_before;
    u64 sh4_exec = sh4_budget;
    u64 arm_exec = AICA::g_aica_arm_ins - dbg_arm_before;
    static u64 acc_sh4 = 0, acc_arm = 0, acc_bud = 0;
    static u32 fcnt = 0;
    static auto t0 = std::chrono::steady_clock::now();
    acc_sh4 += sh4_exec;
    acc_arm += arm_exec;
    acc_bud += sh4_budget;
    fcnt++;
    auto now = std::chrono::steady_clock::now();
    f64 el = std::chrono::duration<f64>(now - t0).count();
    if (el >= 1.0) {
        [[maybe_unused]] f64 bud_pf = static_cast<f64>(acc_bud) / fcnt;
        [[maybe_unused]] f64 emu_mhz = bud_pf * 59.94 / 1e6;
        DC_DIAGF("\n[perf] EMU %.1f MHz (%.0f cyc/frame) | host %.1f fps, SH4 %.1f eq-MHz | AICA-ARM %.1f MIPS",
               emu_mhz, bud_pf,
               fcnt / el, static_cast<f64>(acc_sh4) / el / 1e6, static_cast<f64>(acc_arm) / el / 1e6);
#if DC_DIAG
        DC_DIAGF("\n[sq] SQ-writes/frame=%.0f  PREF-flushes/frame=%.1f",
                 static_cast<f64>(cpu.dbg_sq_writes) / fcnt, static_cast<f64>(cpu.dbg_sq_flushes) / fcnt);
        cpu.dbg_sq_writes = cpu.dbg_sq_flushes = 0;
        if (cpu.wince_tlb_hack) {
            DC_DIAGF("\n[wince] tlb-fill/frame=%.1f  data=%.1f instr=%.1f  unresolved/frame=%.1f  refill-cyc/frame=%.0f",
                     static_cast<f64>(cpu.dbg_wince_tlb_fill) / fcnt, static_cast<f64>(cpu.dbg_wince_tlb_data_fill) / fcnt,
                     static_cast<f64>(cpu.dbg_wince_tlb_instr_fill) / fcnt, static_cast<f64>(cpu.dbg_wince_tlb_fail) / fcnt,
                     static_cast<f64>(cpu.dbg_wince_tlb_cycles) / fcnt);
        }
        cpu.dbg_wince_tlb_fill = cpu.dbg_wince_tlb_data_fill = cpu.dbg_wince_tlb_instr_fill = 0;
        cpu.dbg_wince_tlb_fail = cpu.dbg_wince_tlb_cycles = 0;
        DC_DIAGF("\n[tramp] ldcsr=%.2f ldtlb=%.3f rte=%.2f fsqrt=%.2f fsqrtdr=%.2f ldsfpscr=%.3f frchg=%.2f fschg=%.2f  (per frame)",
                 static_cast<f64>(cpu.dbg_ldcsr_count) / fcnt, static_cast<f64>(cpu.dbg_ldtlb_count) / fcnt, static_cast<f64>(cpu.dbg_rte_count) / fcnt,
                 static_cast<f64>(cpu.dbg_fsqrt_count) / fcnt, static_cast<f64>(cpu.dbg_fsqrtdr_count) / fcnt, static_cast<f64>(cpu.dbg_ldsfpscr_count) / fcnt,
                 static_cast<f64>(cpu.dbg_frchg_count) / fcnt, static_cast<f64>(cpu.dbg_fschg_count) / fcnt);
        cpu.dbg_ldcsr_count = cpu.dbg_ldtlb_count = cpu.dbg_rte_count = cpu.dbg_fsqrt_count = cpu.dbg_fsqrtdr_count = 0;
        cpu.dbg_ldsfpscr_count = cpu.dbg_frchg_count = cpu.dbg_fschg_count = 0;
#endif
#if DC_BRANCH_STATS
        cpu.dump_branch_stats();
#endif
#if DC_PRPIN_STATS
        {
            u64 tot = cpu.dbg_prpin_blocks, cand = cpu.dbg_prpin_cand, pin = cpu.dbg_prpin_pinned;
            f64 cpct = tot ? 100.0 * static_cast<f64>(cand) / static_cast<f64>(tot) : 0.0;
            f64 ppct = tot ? 100.0 * static_cast<f64>(pin) / static_cast<f64>(tot) : 0.0;
            u64 szb = cpu.dbg_szsens_blocks, slb = cpu.dbg_slicesens_blocks;
            f64 szpct = tot ? 100.0 * static_cast<f64>(szb) / static_cast<f64>(tot) : 0.0;
            f64 slpct = tot ? 100.0 * static_cast<f64>(slb) / static_cast<f64>(tot) : 0.0;
            printf("\n[prpin] blocks=%llu  FPvec-cand=%llu(%.3f%%)  pinned=%llu(%.3f%%)  sz-blocked=%llu  pr1-stray=%llu"
                   "  || SZ-sens(FMOV)=%llu(%.2f%%)  slice-guarded=%llu(%.2f%%)  [fp_pr_pin=%d]",
                   (unsigned long long)tot, (unsigned long long)cand, cpct,
                   (unsigned long long)pin, ppct,
                   (unsigned long long)cpu.dbg_prpin_szblock, (unsigned long long)cpu.dbg_prpin_oddslice,
                   (unsigned long long)szb, szpct, (unsigned long long)slb, slpct,
                   (i32)cpu.fp_pr_pin);
            u64 szf = cpu.dbg_szsens_first, szm = cpu.dbg_multi_sz_blocks;
            printf("  || FMOV-PCs=%llu  runs-at-BOTH-SZ=%llu(%.2f%%)  [global SZ-changes: fschg=%llu lds=%llu]",
                   (unsigned long long)szf, (unsigned long long)szm,
                   szf ? 100.0 * static_cast<f64>(szm) / static_cast<f64>(szf) : 0.0,
                   (unsigned long long)cpu.dbg_fschg_count, (unsigned long long)cpu.dbg_ldsfpscr_count);
            fflush(stdout);
        }
#endif
#if DC_JIT_STATS
        {
            static FILE *sf = nullptr;
            if (!sf) {
                sf = fopen("emusyne_jit_stats.txt", "w");
                if (sf) {
                    fprintf(sf, "# emusyne async-JIT compile-backlog stats -- one line/sec.\n"
                                      "# nat%%=native-dispatch share; disp/s=nat+cached; enq/s,comp/s=jobs queued/compiled;\n"
                                      "# ranpend/s=ran-cached-because-compile-in-flight; qdepth=cur/peak; ctime=worker compile ms avg/max\n");
                    fflush(sf);
                }
            }
            u64 nd = cpu.st_native_disp, cd = cpu.st_cached_disp, tot = nd + cd;
            f64 natpct = tot ? 100.0 * static_cast<f64>(nd) / static_cast<f64>(tot) : 0.0;
            static u64 comp_prev = 0, cns_prev = 0;
            u64 comp_now = cpu.async_jit.compiled();
            u64 comp_win = comp_now - comp_prev;
            comp_prev = comp_now;
            u64 cns_now = cpu.async_jit.compile_ns_total();
            u64 cns_win = cns_now - cns_prev;
            cns_prev = cns_now;
            size_t qcur = cpu.async_jit.depth();
            size_t qpk = cpu.async_jit.take_peak();
            f64 cavg = comp_win ? static_cast<f64>(cns_win) / static_cast<f64>(comp_win) / 1e6 : 0.0;
            f64 cmax = static_cast<f64>(cpu.async_jit.take_compile_ns_max()) / 1e6;
            static f64 t_acc = 0.0;
            t_acc += el;
            char line[256];
            snprintf(line, sizeof line, "%5.0f  nat=%5.1f%%  disp/s=%.0f(%.0f+%.0f)  enq/s=%.0f  comp/s=%.0f  ranpend/s=%.0f  qdepth=%zu/%zu  ctime=%.2f/%.2fms\n",
                     t_acc, natpct, static_cast<f64>(tot) / el, static_cast<f64>(nd) / el, static_cast<f64>(cd) / el,
                     static_cast<f64>(cpu.st_enq) / el, static_cast<f64>(comp_win) / el, static_cast<f64>(cpu.st_ran_pending) / el, qcur, qpk, cavg, cmax);
            printf("[jitstats] %s", line);
            if (sf) {
                fputs(line, sf);
                fflush(sf);
            }
            cpu.st_native_disp = cpu.st_cached_disp = cpu.st_enq = cpu.st_ran_pending = 0;
        }
#endif
        acc_sh4 = acc_arm = acc_bud = 0;
        fcnt = 0;
        t0 = now;
    }
}
#endif

}
