// chu chu rocket
// AICA stub
// It'll try to read the 32-bit word @ 0x8000F8 and expect it to have the value 0x43455845, it just hangs if that address contains anything else

#include <cassert>
#include <chrono>
#include <ctime>

#include "dreamcast.h"
#include "dc_bus.h"
#include "fastmem/dc_fastmem.h"
#include "system/dreamcast/dc_diag.h"
#include "helpers/elf_helpers.h"
#include "helpers/multisize_memaccess.h"
#include "helpers/hardware_session.h"


#define IP_BIN

#define JITTER 448

jsm_system *DC_new()
{
    return new DREAMCAST::core();
}

void DC_delete(jsm_system *sys) {
    delete sys;
}

#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS || DC_ARM_INS
namespace AICA { extern u64 g_aica_arm_ins; }
#endif

extern u32 (*gdb_va_translate)(void *ctx, u32 va);
extern void *gdb_va_translate_ctx;

namespace DREAMCAST {

void core::enable_tracing()
{
    assert(1 == 0);
}

void core::disable_tracing()
{
    assert(1 == 0);
}

void core::play()
{
    holly.cur_output = static_cast<u32 *>(holly.display->output[0]);
    ensure_flash_bound();
    sync_rtc();
    fixup_flash();
}

void core::pause()
{

}

void core::stop()
{
    holly.copy_fb();
}

void core::get_framevars(framevars &out)
{
    out.master_cycle = master_cycles;
    out.master_frame = holly.master_frame;
    out.last_used_buffer = holly.display->active_draw_buffer;
    out.executed_instructions = cpu.retired_instr;
}

static void cdda_mix_trampoline(void *ctx, i32 &l, i32 &r) {
    static_cast<GDROM::DRIVE *>(ctx)->mix_cdda(l, r);
}

void core::reset()
{
    cpu.reset();
    ::gdb_va_translate = [](void *ctx, u32 va) -> u32 { return static_cast<SH4::core *>(ctx)->translate_debug(va); };
    ::gdb_va_translate_ctx = &cpu;
    aica.reset();
    holly.reset();
    gdrom.reset();
    g2.reset();
    aica.cdda_ctx = &gdrom;
    aica.cdda_mix = &cdda_mix_trampoline;
    sync_aica_rtc();
    scheduler.clear();
    master_cycles = 0;

    ensure_flash_bound();
    sync_rtc();
    fixup_flash();

    schedule_frame(0, true);

    if (sideloaded.has) {
        do_sideload();
    }
}


void core::killall()
{

}

void core::new_frame(u64 clockc)
{
    clock.frame_start_cycle = clockc;
    holly.master_frame++;
    holly.new_frame();
    maple.per_frame();
}

enum frame_events {
    evt_EMPTY = 0,
    evt_FRAME_START,
    evt_VBLANK_IN,
    evt_VBLANK_OUT,
    evt_FRAME_END,
};

void core::vblank(u64 clk, bool status) {
    if (status) holly.vblank_in();
    else holly.vblank_out();
}

void core::hblank(u64 clk, bool status) {

}


static void vblank(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
    th->vblank(clock - jitter, key);
}

static void hblank(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
    th->hblank(clock - jitter, key);
}

void do_next_scheduled_frame(void *bound_ptr, u64 key, u64 current_clock, u32 jitter)
{
    auto *th = static_cast<core *>(bound_ptr);
    th->holly.end_frame();
    th->schedule_frame(current_clock - jitter, false);
}


void core::schedule_frame(u64 start_clock, bool is_first)
{
    if (!is_first) {
        new_frame(start_clock);
        clock.frame_start_cycle = start_clock;
    }
    else {
        holly.recalc_frame_timing();
        aica.schedule_first();
    }

    i64 cur_clock = start_clock;

    holly.schedule_frame(&DREAMCAST::vblank, cur_clock);

    scheduler.only_add_abs_w_tag(start_clock + holly.timing.cycles_per_frame, 0, this, &do_next_scheduled_frame, nullptr, 1);
}

bool core::bring_up_hw_fastmem() {
    if (cpu.hw_fastmem) return true;
    if (cpu.fastmem_base) { cpu.hw_fastmem = true; cpu.drop_block_cache(); return true; }
    u8 *newram = nullptr;
    u8 *base = dc_fastmem::setup(&cpu, RAM, &newram);
    if (!base) return false;
    free(RAM); RAM = newram; cpu.ram_base = newram; cpu.fastmem_base = base; cpu.hw_fastmem = true;
    cpu.bake_state_fn = &dc_fastmem::bake_page_state;
    cpu.bake_protect_fn = &dc_fastmem::bake_protect;
    cpu.bake_flush_fn = &dc_fastmem::bake_take_flush;
    setup_mmap();
    cpu.drop_block_cache();
    return true;
}

static bool dc_wince_tlb_approved(const char *product_id) {
    static const char *const approved[] = {
        "MK-51035", // Half-Life
        "T40301N", // Armada
        "HDR-0055", // Hello Kitty - Lovely Fruit Park
        "T40209N", // StarLancer
        "SEGA-001", // Rune Jade, patched image carries a generic IP.BIN id
        "UNRELEASED", // Half-Life Spanish prototype, generic proto id
        "T-36806N", // Tomb Raider - The Last Revelation
        "HDR-0090", // Hello Kitty - Waku Waku Cookies
        "T1205N", // Resident Evil 2
        "T36810N", // Urban Chaos
        "T9504M", // Nightmare Creatures II
        "T41902N", // Railroad Tycoon II
        "T42101N", // Wild Metal
        "T-40502-N", // Hidden & Dangerous
        "T40214N", // The Next Tetris - On-Line Edition
        "T12509N", // Super Runabout - San Francisco Edition
        "T36812N", // Tomb Raider Chronicles
    };
    for (const char *p : approved) if (std::strcmp(p, product_id) == 0) return true;
    return false;
}

void core::mmu_relayout_now() {
    if (RAM && !cpu.mmu_win_base) {
        const char *ip = static_cast<const char *>(RAM) + 0x8040;
        u32 n = 0; for (; n < 10 && ip[n] > ' '; ++n) disc_product_id[n] = ip[n];
        disc_product_id[n] = 0;
        disc_wince_approved = dc_wince_tlb_approved(disc_product_id);
        fprintf(stderr, "[dc] IP.BIN product='%s' wince-approved=%d\n", disc_product_id, disc_wince_approved);
    }
    if (dc_fastmem::el1_active()) {
        u8 *win = nullptr, *ram = nullptr;
        if (!dc_fastmem::relayout_el1(&win, &ram) || ram != RAM) {
            cpu.mmu_premap = false;
            cpu.premap_clear();
            cpu.ci_win = false;
            cpu.mmu_hostmem = false;
            cpu.jit_mmu = false;
            cpu.jit_full_flush();
            printf("\n[DC] MMU-on: no EL1 stage-1 MMU backend; software MMU fallback\n");
            return;
        }
        cpu.hw_fastmem = false;
        cpu.mmu_win_base = win;
        cpu.mmu_hostmem = true;
        cpu.mmu_premap = want_premap;
        cpu.sq_flush_phys_enable = want_sq_burst;
        cpu.wince_tlb_hack = (wince_tlb_mode == 1)         ? 2u
                           : (wince_tlb_mode == 2 && disc_wince_approved) ? 2u : 0u;
        cpu.ci_win = cpu.ci_hostmem;
        cpu.mmu_map = &dc_fastmem::mmu_map_page; cpu.mmu_flush_cb = &dc_fastmem::mmu_flush;
        cpu.mmu_unmap_cb = &dc_fastmem::mmu_unmap_page;
        cpu.mmu_asid_cb = &dc_fastmem::mmu_set_asid;
        cpu.jit_mmu = cpu.jit_enable && want_hostmem;
        cpu.jit_full_flush();
        static bool relayout_kick_el1 = false;
        scheduler.only_add_abs(scheduler.current_time(), 0, this,
                               [](void *, u64, u64, u32) {}, &relayout_kick_el1);
        printf("\n[DC] MMU-on: EL1 stage-1 host-MMU window up (flat 4KB leaves)\n");
        return;
    }
    if (cpu.mmu_win_base) {
        cpu.mmu_premap = cpu.mmu_hostmem && want_premap;
        if (!cpu.mmu_premap) cpu.premap_clear();
        cpu.sq_flush_phys_enable = want_sq_burst;
        cpu.ci_win = cpu.ci_hostmem && cpu.mmu_hostmem;
        cpu.jit_mmu = cpu.jit_enable && want_hostmem && cpu.mmu_hostmem;
        dc_fastmem::set_ti_lazy(ti_lazy_mode == 1 || (ti_lazy_mode == 2 && disc_wince_approved));
        return;
    }
    if ((!cpu.jit_enable || !want_hostmem) && !cpu.ci_hostmem) { cpu.jit_mmu = false; return; }
    if (cpu.jit_async) cpu.async_jit.drain();
    gdrom.dma_complete_now();
    u8 *newram = nullptr, *win = nullptr;
    if (!dc_fastmem::setup_mmu(&cpu, RAM, &newram, &win)) { cpu.jit_mmu = false; return; }
    bool was_window = (cpu.fastmem_base != nullptr);
    if (!was_window) free(RAM);
    RAM = newram; cpu.ram_base = newram;
    setup_mmap();
    if (was_window) { dc_fastmem::teardown(cpu.fastmem_base); cpu.fastmem_base = nullptr; }
    cpu.hw_fastmem = false;
    cpu.mmu_win_base = win; cpu.mmu_hostmem = true;
    cpu.mmu_premap = want_premap;
    cpu.sq_flush_phys_enable = want_sq_burst;
    cpu.wince_tlb_hack = (wince_tlb_mode == 1)         ? 2u
                       : (wince_tlb_mode == 2 && disc_wince_approved) ? 2u : 0u;
    dc_fastmem::set_ti_lazy(ti_lazy_mode == 1 || (ti_lazy_mode == 2 && disc_wince_approved));
    cpu.ci_win = cpu.ci_hostmem;
    cpu.mmu_map = &dc_fastmem::mmu_map_page; cpu.mmu_flush_cb = &dc_fastmem::mmu_flush;
    cpu.mmu_unmap_cb = &dc_fastmem::mmu_unmap_page;
    cpu.mmu_asid_cb = &dc_fastmem::mmu_set_asid;
    cpu.bake_state_fn = nullptr;
    cpu.bake_protect_fn = nullptr;
    cpu.codeprot_protect_cb = &dc_fastmem::codeprot_protect;
    cpu.codeprot_write_cb = &dc_fastmem::codeprot_write;
    dc_fastmem::set_codeprot(cpu.codeprot_on);
    cpu.bake_flush_fn = &dc_fastmem::codeprot_take_flush;
    cpu.jit_mmu = cpu.jit_enable && want_hostmem;
    cpu.jit_full_flush();
    static bool relayout_kick_sch = false;
    scheduler.only_add_abs(scheduler.current_time(), 0, this,
                           [](void *, u64, u64, u32) {}, &relayout_kick_sch);
    printf("\n[DC] MMU-on relayout: contiguous RAM, flat 4KB host-MMU window pool up\n");
}

u32 core::finish_frame()
{
#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS
    u64 dbg_sh4_before = master_cycles;
    u64 dbg_arm_before = AICA::g_aica_arm_ins;
#endif
    ensure_flash_bound();
    sync_rtc();
    aica.compile_dsp_if_pending();
    // MoltenVK/Metal flips FTZ.
    cpu.regs.FPSCR_set(cpu.regs.FPSCR_get());
    cpu.select_debug_handlers(::dbg.do_debug);
    if (::dbg.do_debug) scheduler.run_til_tag<true>(1);
    else scheduler.run_til_tag<false>(1);
#if DC_DUMPRAM
    {
        static u64 fr = 0;
        if (fr == static_cast<u64>(DC_DUMPRAM)) {
            FILE *f = fopen("dc_ramdump.bin", "wb");
            if (f) { const u8 *rb = static_cast<const u8 *>(cpu.ram_base);
                fwrite(rb, 1, 0x1000000u, f);
                fclose(f); fprintf(stderr, "[dumpram] wrote 16MB logical RAM at frame %llu\n", (unsigned long long)fr); }
        }
        fr++;
    }
#endif
#if DC_HASHLOG || DC_HASHCHK
    {
        static FILE *hf = nullptr; static bool done = false; static u64 frame = 0;
        if (!hf && !done) { hf = fopen("dc_hashlog.bin", DC_HASHLOG ? "wb" : "rb"); if (!hf) done = true; }
        if (hf) {
            const u8 *rb = static_cast<const u8 *>(cpu.ram_base);
            u64 h = 1469598103934665603ull;
            for (u32 i = 0; i < 0x1000000u; i++) { h ^= rb[i]; h *= 1099511628211ull; }
#if DC_HASHLOG
            fwrite(&h, 8, 1, hf);
#else
            u64 ref = 0; if (fread(&ref, 8, 1, hf) != 1) { done = true; fclose(hf); hf = nullptr; }
            else if (ref != h) {
                fprintf(stderr, "[hashchk] *** DIVERGENCE at frame %llu: ref=%016llx got=%016llx\n",
                        (unsigned long long)frame, (unsigned long long)ref, (unsigned long long)h);
                done = true; fclose(hf); hf = nullptr;
            }
#endif
            frame++;
        }
    }
#endif
#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS
    u64 sh4_budget = master_cycles - dbg_sh4_before;
    u64 sh4_exec = sh4_budget;
    u64 arm_exec = AICA::g_aica_arm_ins - dbg_arm_before;
    static u64 acc_sh4 = 0, acc_arm = 0, acc_bud = 0;
    static u32 fcnt = 0;
    static auto t0 = std::chrono::steady_clock::now();
    acc_sh4 += sh4_exec; acc_arm += arm_exec; acc_bud += sh4_budget; fcnt++;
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
            if (!sf) { sf = fopen("emusyne_jit_stats.txt", "w");
                if (sf) { fprintf(sf, "# emusyne async-JIT compile-backlog stats -- one line/sec.\n"
                                      "# nat%%=native-dispatch share; disp/s=nat+cached; enq/s,comp/s=jobs queued/compiled;\n"
                                      "# ranpend/s=ran-cached-because-compile-in-flight; qdepth=cur/peak; ctime=worker compile ms avg/max\n");
                          fflush(sf); } }
            u64 nd = cpu.st_native_disp, cd = cpu.st_cached_disp, tot = nd + cd;
            f64 natpct = tot ? 100.0 * static_cast<f64>(nd) / static_cast<f64>(tot) : 0.0;
            static u64 comp_prev = 0, cns_prev = 0;
            u64 comp_now = cpu.async_jit.compiled(); u64 comp_win = comp_now - comp_prev; comp_prev = comp_now;
            u64 cns_now = cpu.async_jit.compile_ns_total(); u64 cns_win = cns_now - cns_prev; cns_prev = cns_now;
            size_t qcur = cpu.async_jit.depth(); size_t qpk = cpu.async_jit.take_peak();
            f64 cavg = comp_win ? static_cast<f64>(cns_win) / static_cast<f64>(comp_win) / 1e6 : 0.0;
            f64 cmax = static_cast<f64>(cpu.async_jit.take_compile_ns_max()) / 1e6;
            static f64 t_acc = 0.0; t_acc += el;
            char line[256];
            snprintf(line, sizeof line, "%5.0f  nat=%5.1f%%  disp/s=%.0f(%.0f+%.0f)  enq/s=%.0f  comp/s=%.0f  ranpend/s=%.0f  qdepth=%zu/%zu  ctime=%.2f/%.2fms\n",
                     t_acc, natpct, static_cast<f64>(tot) / el, static_cast<f64>(nd) / el, static_cast<f64>(cd) / el,
                     static_cast<f64>(cpu.st_enq) / el, static_cast<f64>(comp_win) / el, static_cast<f64>(cpu.st_ran_pending) / el, qcur, qpk, cavg, cmax);
            printf("[jitstats] %s", line);
            if (sf) { fputs(line, sf); fflush(sf); }
            cpu.st_native_disp = cpu.st_cached_disp = cpu.st_enq = cpu.st_ran_pending = 0;
        }
#endif
        acc_sh4 = acc_arm = acc_bud = 0; fcnt = 0; t0 = now;
    }
#endif
    return 0;
}

u32 core::finish_scanline()
{
    assert(1 == 0);
    return 0;
}

u32 core::step_master(u32 howmany)
{
    if (!bios_ok) return 0;
    cpu.select_debug_handlers(::dbg.do_debug);
    scheduler.run_for_cycles(howmany);
    holly.copy_fb();
    return 0;
}

void core::load_BIOS(multi_file_set &mfs)
{
    u32 found = 0;
    for (u32 i = 0; i < mfs.files.size(); i++) {
        read_file_buf *rfb = &mfs.files[i];
        if (!strcmp(rfb->name, "dc_boot.bin")) {
            BIOS.copy_from_buf(rfb->buf);
            found++;
        }
        else if (!strcmp(rfb->name, "dc_flash.bin")) {
            flash.buf.copy_from_buf(rfb->buf);
            persistent_store &store = pios.flash.nvram.store;
            store.init_data = flash.buf.ptr;
            store.init_data_size = flash.buf.sz;
            found++;
        }
        else {
            printf("\n UNKNOWN FILE? %s", rfb->name);
        }
    }
    bios_ok = (found == 2);
    if (!bios_ok) {
        // The SH4 reset vector 0xA0000000 lives in the BIOS ROM.
        printf("\n[dreamcast] BIOS not loaded (need dc_boot.bin + dc_flash.bin in the configured BIOS dir);"
               " the machine will not run. Configure the Dreamcast BIOS directory.");
        fflush(stdout);
    }
}

static void DCIO_close_drive(jsm_system *ptr) { static_cast<core *>(ptr)->gdrom.close_drive(); }
static void DCIO_open_drive(jsm_system *ptr) { static_cast<core *>(ptr)->gdrom.open_drive(); }
static void DCIO_remove_disc(jsm_system *ptr) { static_cast<core *>(ptr)->gdrom.remove_disc(); }

static void DCIO_insert_disc(jsm_system *ptr, physical_io_device &pio, multi_file_set &mfs)
{
    printf("\nJSM INSERT DISC");
    auto *th = static_cast<core *>(ptr);
    th->gdrom.insert_disc(mfs);
}

static void DCIO_load_program(jsm_system *system, multi_file_set &mfs, physical_io_device &) {
    static_cast<core *>(system)->sideload(mfs);
}

static void setup_crt(JSM_DISPLAY *d)
{
    d->kind = jsm::CRT;
    d->enabled = true;

    d->fps = 59.94;
    // removed: d->fps_override_hint = 60;

    d->pixelometry.cols.left_hblank = 0;
    d->pixelometry.cols.right_hblank = 168;
    d->pixelometry.cols.visible = 640;
    d->pixelometry.cols.max_visible = 640;
    d->pixelometry.offset.x = 0;

    d->pixelometry.rows.top_vblank = 0;
    d->pixelometry.rows.visible = 480;
    d->pixelometry.rows.max_visible = 480;
    d->pixelometry.rows.bottom_vblank = 48;
    d->pixelometry.offset.y = 0;

    d->geometry.physical_aspect_ratio.width = 4;
    d->geometry.physical_aspect_ratio.height = 3;

    d->pixelometry.overscan.left = d->pixelometry.overscan.right = d->pixelometry.overscan.top = d->pixelometry.overscan.bottom = 0;
}

void core::describe_io()
{
    if (described_inputs) return;
    described_inputs = true;

    pios.chassis.init(HID_CHASSIS, true, true, true, true);
    HID_digital_button *b = &pios.chassis.chassis.digital_buttons.emplace_back();
    snprintf(b->name, sizeof(b->name), "Power");
    b->state = 1;
    b->common_id = DBCID_ch_power;

    b = &pios.chassis.chassis.digital_buttons.emplace_back();
    b->common_id = DBCID_ch_reset;
    snprintf(b->name, sizeof(b->name), "Reset");
    b->state = 0;

    pios.optical_drive.init(HID_DISC_DRIVE, true, true, true, false);
    pios.optical_drive.disc_drive.mechanism = DDM_tray;
    pios.optical_drive.disc_drive.insert_disc = &DCIO_insert_disc;
    pios.optical_drive.disc_drive.remove_disc = &DCIO_remove_disc;
    pios.optical_drive.disc_drive.open_drive = &DCIO_open_drive;
    pios.optical_drive.disc_drive.close_drive = &DCIO_close_drive;

    pios.program_loader.init(HID_CART_PORT, true, true, true, false);
    pios.program_loader.cartridge_port.load_cart = &DCIO_load_program;

    pios.display.init(HID_DISPLAY, true, true, false, true);
    setup_crt(&pios.display.display);
    pios.display.display.allocate_output(0, 640 * 480 * 4);
    pios.display.display.allocate_output(1, 640 * 480 * 4);
    pios.display.display.output_debug_metadata[0] = nullptr;
    pios.display.display.output_debug_metadata[1] = nullptr;
    pios.display.display.active_draw_buffer = 0;
    holly.cur_output = static_cast<u32 *>(pios.display.display.output[0]);
    holly.display = &pios.display.display;

    pios.flash.init(HID_NVRAM, 1, 1, 0, 0);
    snprintf(pios.flash.nvram.label, sizeof(pios.flash.nvram.label), "system flash");
    persistent_store &store = pios.flash.nvram.store;
    store.requested_size = 128 * 1024;
    store.fill_value = 0xFF;
    store.persistent = true;
    store.ready_to_use = false;
    snprintf(store.ext, sizeof(store.ext), "flash");

    pios.rtc.init(HID_RTC, 1, 1, 0, 0);
    pios.rtc.rtc.present = true;
    pios.rtc.rtc.has_date = true;
    snprintf(pios.rtc.rtc.label, sizeof(pios.rtc.rtc.label), "AICA RTC");

    setup_audio();
}

bool core::populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) {
    hardware_catalog &catalog = get_hardware_catalog();
    for (MAPLE::PORT &port : maple.ports) {
        port.device_kind = MAPLE::DK_NONE;
        port.device_ptr = nullptr;
        port.read_device = nullptr;
        port.write_device = nullptr;
        port.per_frame_device = nullptr;
    }

    const device_type_description *controller_type = catalog.find_device_type({"dreamcast.controller"});
    const device_type_description *vmu_type = catalog.find_device_type({"dreamcast.vmu"});
    if (!controller_type || !vmu_type) {
        error.kind = SEK_unknown_device_type;
        error.item_id = !controller_type ? "dreamcast.controller" : "dreamcast.vmu";
        error.message = "Dreamcast peripheral type is not registered";
        return false;
    }
    device_instance *controller_instances[4]{};
    static constexpr const char *maple_ports[]{
        "maple.a",
        "maple.b",
        "maple.c",
        "maple.d",
    };
    for (u32 port = 0; port < 4; port++) {
        controller_instances[port] = session.create_independent_device(*controller_type, 0, error);
        if (!controller_instances[port] ||
            !session.attach(root_device_id, {maple_ports[port]}, controller_instances[port]->id, {"maple"}, DR_attached,
                error))
            return false;
    }
    for (u32 slot = 0; slot < 2; slot++) {
        device_instance *vmu = session.create_independent_device(*vmu_type, 0, error);
        if (!vmu ||
            !session.attach(controller_instances[0]->id, {slot == 0 ? "expansion.1" : "expansion.2"}, vmu->id,
                {"maple.expansion"}, DR_attached, error))
            return false;
    }

    return true;
}

void core::setup_audio() {
    pios.audio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    JSM_AUDIO_CHANNEL *chan = &pios.audio.audio_channel;
    chan->sample_rate = 44100;
    chan->left = chan->right = 1;
    chan->num = 2;

    pios.vmu_audio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    chan = &pios.vmu_audio.audio_channel;
    chan->sample_rate = 44100;
    chan->left = chan->right = 1;
    chan->num = 2;
    chan->low_pass_filter = 8000;
    chan->mix_volume = 0.40f;
}

void core::set_audio_ring(audio_output_ring *ring) {
    aica.out_ring = ring;
}

void core::audio_rings_ready() {
    aica.out_ring = pios.audio.audio_channel.ring;
    aica.vmu_beep_ring = pios.vmu_audio.audio_channel.ring;
}

static i64 dc_days_from_civil(i32 y, u32 m, u32 d) {
    y -= m <= 2;
    i32 era = (y >= 0 ? y : y - 399) / 400;
    u32 yoe = static_cast<u32>(y - era * 400);
    u32 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<i64>(era) * 146097 + static_cast<i64>(doe) - 719468;
}

static void dc_civil_from_days(i64 z, i32 &y, u32 &m, u32 &d) {
    z += 719468;
    i64 era = (z >= 0 ? z : z - 146096) / 146097;
    u32 doe = static_cast<u32>(z - era * 146097);
    u32 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<i32>(yoe) + static_cast<i32>(era) * 400;
    u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    u32 mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);
}

static u32 dc_seconds_since_1950(const rtc_datetime &t) {
    i64 days = dc_days_from_civil(t.year, t.month, t.day) - dc_days_from_civil(1950, 1, 1);
    return static_cast<u32>(days * 86400 + static_cast<i64>(t.hour) * 3600 + static_cast<i64>(t.minute) * 60 + t.second);
}

rtc_datetime core::rtc_seed_datetime() {
    JSM_RTC &pio = pios.rtc.rtc;
    if (pio.wall_valid) return pio.source == RTC_SOURCE_USER ? pio.user : pio.wall;
    rtc_datetime dt;
    time_t now = time(nullptr);
    struct tm lt = *localtime(&now);
    dt.year = static_cast<u16>(lt.tm_year + 1900); dt.month = static_cast<u8>(lt.tm_mon + 1); dt.day = static_cast<u8>(lt.tm_mday);
    dt.hour = static_cast<u8>(lt.tm_hour); dt.minute = static_cast<u8>(lt.tm_min); dt.second = static_cast<u8>(lt.tm_sec); dt.weekday = static_cast<u8>(lt.tm_wday);
    return dt;
}

void core::sync_aica_rtc() {
    aica.rtc.counter = dc_seconds_since_1950(rtc_seed_datetime());
}

bool core::get_current_rtc_epoch(i64 &epoch_out) {
    // days_since_1950(1970) offset: 20 years + 5 leap days
    i64 secs_since_1970_local = static_cast<i64>(aica.rtc.counter) - static_cast<i64>(20 * 365 + 5) * 86400;
    i64 days = secs_since_1970_local / 86400;
    i64 sod = secs_since_1970_local % 86400;
    if (sod < 0) { sod += 86400; days -= 1; }
    i32 y; u32 mo, d;
    dc_civil_from_days(days, y, mo, d);
    struct tm lt{};
    lt.tm_year = y - 1900; lt.tm_mon = static_cast<i32>(mo) - 1; lt.tm_mday = static_cast<i32>(d);
    lt.tm_hour = static_cast<i32>(sod / 3600); lt.tm_min = static_cast<i32>((sod % 3600) / 60); lt.tm_sec = static_cast<i32>(sod % 60);
    lt.tm_isdst = -1;
    epoch_out = static_cast<i64>(mktime(&lt));
    return true;
}

bool core::set_current_rtc_local(i64 local_seconds) {
    if (local_seconds < 0) return false;
    i64 days = local_seconds / 86400;
    const i64 sod = local_seconds % 86400;
    i32 y; u32 mo, d;
    dc_civil_from_days(days, y, mo, d);
    JSM_RTC &p = pios.rtc.rtc;
    rtc_datetime &dt = p.user;
    dt.year = static_cast<u16>(y); dt.month = static_cast<u8>(mo); dt.day = static_cast<u8>(d);
    dt.hour = static_cast<u8>(sod / 3600); dt.minute = static_cast<u8>(sod / 60 % 60); dt.second = static_cast<u8>(sod % 60);
    dt.weekday = static_cast<u8>((days + 4) % 7); // 1970-01-01 was a Thursday
    p.source = RTC_SOURCE_USER;
    p.wall_valid = true;
    sync_aica_rtc();
    return true;
}

bool core::set_current_rtc_epoch(i64 epoch) {
    if (epoch < 0) return false;
    time_t t = static_cast<time_t>(epoch);
    struct tm lt = *localtime(&t);
    JSM_RTC &p = pios.rtc.rtc;
    rtc_datetime &dt = p.user;
    dt.year = static_cast<u16>(lt.tm_year + 1900); dt.month = static_cast<u8>(lt.tm_mon + 1); dt.day = static_cast<u8>(lt.tm_mday);
    dt.hour = static_cast<u8>(lt.tm_hour); dt.minute = static_cast<u8>(lt.tm_min); dt.second = static_cast<u8>(lt.tm_sec);
    dt.weekday = static_cast<u8>(lt.tm_wday);
    p.source = RTC_SOURCE_USER;
    p.wall_valid = true;
    sync_aica_rtc();
    return true;
}

void core::sync_rtc() {
    JSM_RTC &p = pios.rtc.rtc;
    bool seed = false;
    rtc_datetime dt;
    if (!rtc_seeded) {
        dt = rtc_seed_datetime();
        seed = true; rtc_seeded = true;
    } else if (p.reseed) {
        dt = (p.source == RTC_SOURCE_USER) ? p.user : p.wall;
        seed = true; p.reseed = false;
    }
    if (seed) rtc_base = dc_seconds_since_1950(dt);
}


// Thank you for this Deecey
void core::CPU_state_after_boot_rom()
{
    cpu.regs.SR_set(0x600000f0);
    cpu.regs.FPSCR_set(0x00040001);

    cpu.regs.R[0] = 0x8c010000; //0xAC0005D8;
    cpu.regs.R[1] = 0x00000808; // 0x00000009;
    cpu.regs.R[2] = 0x8c00e070; // 0xAC00940C;
    cpu.regs.R[3] = 0x8c010000; // 0;
    cpu.regs.R[4] = 0x8c010000; //0xAC008300;
    cpu.regs.R[5] = 0xF4000000;
    cpu.regs.R[6] = 0xF4002000;
    cpu.regs.R[7] = 0x00000044;
    cpu.regs.R[8] = 0;
    cpu.regs.R[9] = 0;
    cpu.regs.R[10] = 0;
    cpu.regs.R[11] = 0;
    cpu.regs.R[12] = 0;
    cpu.regs.R[13] = 0;
    cpu.regs.R[14] = 0;
    cpu.regs.R[15] = 0x8c00f400;

    cpu.regs.R_[0] = 0x600000F0;
    cpu.regs.R_[1] = 0x00000808; // 0x500000F1;
    cpu.regs.R_[2] = 0x8c00e070; // 0;
    cpu.regs.R_[3] = 0;
    cpu.regs.R_[4] = 0;
    cpu.regs.R_[5] = 0;
    cpu.regs.R_[6] = 0;
    cpu.regs.R_[7] = 0;

    cpu.regs.fb[0].U32[4] = 0x3F266666;
    cpu.regs.fb[0].U32[5] = 0x3FE66666;
    cpu.regs.fb[0].U32[6] = 0x41840000;
    cpu.regs.fb[0].U32[7] = 0x3F800000;
    cpu.regs.fb[0].U32[8] = 0x80000000;
    cpu.regs.fb[0].U32[9] = 0x80000000;
    cpu.regs.fb[0].U32[11] = 0x3F800000;

    cpu.regs.GBR = 0x8C000000;
    cpu.regs.SSR = 0x40000001;
    cpu.regs.SPC = 0x8C000776;
    cpu.regs.SGR = 0x8D000000;
    cpu.regs.DBR = 0x8C000010;
    cpu.regs.VBR = 0x8c000000; //0x8C000000;
    cpu.regs.PR = 0x8c00e09c; //0x0C00043C;
    cpu.regs.FPUL.u = 0;

    cpu.regs.PC = 0xAC008300;
}

void core::RAM_state_after_boot_rom()
{
    memset(static_cast<u8 *>(RAM), 0, 0x1000000);

    for (u32 i = 0; i < 16; i++) {
        mainbus_write<2, false>(0x8C0000E0 + 2 * i, mainbus_read<2, false>(0x800000FE - 2 * i));
    }
    mainbus_write<4, false>(0xA05F74E4, 0x001FFFFF);

    SH4::sh4_ram_wr(RAM, 0x100, static_cast<u8 *>(BIOS.ptr) + 0x100, 0x3F00);
    SH4::sh4_ram_wr(RAM, 0x8000, static_cast<u8 *>(BIOS.ptr) + 0x8000, 0x1F800);

    mainbus_write<4, false>(0x8C0000B0, 0x8C003C00);
    mainbus_write<4, false>(0x8C0000B4, 0x8C003D80);
    mainbus_write<4, false>(0x8C0000B8, 0x8C003D00);
    mainbus_write<4, false>(0x8C0000BC, 0x8C001000);
    mainbus_write<4, false>(0x8C0000C0, 0x8C0010F0);
    mainbus_write<4, false>(0x8C0000E0, 0x8C000800);

    mainbus_write<4, false>(0x8C0000AC, 0xA05F7000);
    mainbus_write<4, false>(0x8C0000A8, 0xA0200000);
    mainbus_write<4, false>(0x8C0000A4, 0xA0100000);
    mainbus_write<4, false>(0x8C0000A0, 0);
    mainbus_write<4, false>(0x8C00002C, 0);
    mainbus_write<4, false>(0x8CFFFFF8, 0x8C000128);

    mainbus_write<2, false>(0xAC0090D8, 0x5113);
    mainbus_write<2, false>(0xAC00940A, 0xB);
    mainbus_write<2, false>(0xAC00940C, 0x9);

    mainbus_write<4, false>(0x8C000000, 0x00090009);
    mainbus_write<4, false>(0x8C000004, 0x001B0009);
    mainbus_write<4, false>(0x8C000008, 0x0009AFFD);

    mainbus_write<2, false>(0x8C00000C, 0);
    mainbus_write<2, false>(0x8C00000E, 0);

    mainbus_write<4, false>(0x8C000010, 0x00090009);
    mainbus_write<4, false>(0x8C000014, 0x0009002B);

    mainbus_write<4, false>(0x8C000018, 0x00090009);
    mainbus_write<4, false>(0x8C00001C, 0x0009000B);

    mainbus_write<1, false>(0x8C00002C, 0x16);
    mainbus_write<4, false>(0x8C000064, 0x8C008100);
    mainbus_write<2, false>(0x8C000090, 0);
    mainbus_write<2, false>(0x8C000092, -128);

    mainbus_write<4, false>(0x005F8048, 6); // FB_W_CTRL
    mainbus_write<4, false>(0x005F8060, 0x00600000); // FB_W_SOF1
    mainbus_write<4, false>(0x005F8064, 0x00600000); // FB_W_SOF2
    mainbus_write<4, false>(0x005F8044, 0x0080000D); // FB_R_CTRL
    mainbus_write<4, false>(0x005F8050, 0x00200000); // FB_R_SOF1
    mainbus_write<4, false>(0x005F8054, 0x00200000); // FB_R_SOF2
    mainbus_write<4, false>(0x005F8054, 0x00200000); // FB_R_SIZE
    //mainbus_write<4, false>(0x005F805C, 319 | (239 << 10) | (1 << 20));
    mainbus_write<4, false>(0x005F805C, 639 | (479 << 10) | (1 << 20));
    maple.SB_MDST = 0;
    g2.channel[3].io.ST = 0; // SB_DDST
}


void core::sideload(multi_file_set &mfs) {
    sideloaded.has = true;
    strncpy(sideloaded.filename, mfs.files[0].name, sizeof(sideloaded.filename));
    strncpy(sideloaded.path, mfs.files[0].path, sizeof(sideloaded.path));
    sideloaded.exec.copy(&mfs.files[0].buf);
}

void core::do_sideload() {
    CPU_state_after_boot_rom();
    RAM_state_after_boot_rom();

    SH4::sh4_ram_wr(RAM, 0x10000, sideloaded.exec.ptr, sideloaded.exec.size);
    cpu.regs.PC = 0xAC010000;
    //cpu.regs.PC = 0xAC008300; // for IP.BIN
}

}
