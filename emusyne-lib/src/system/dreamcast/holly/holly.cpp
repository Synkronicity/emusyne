#include <cstring>
#include <cassert>
#include <cmath>
#include <chrono>
#include <vector>
#include <algorithm>
#include "system/dreamcast/dc_diag.h"
#include "helpers/multisize_memaccess.h"
#include "helpers/emu_rdtsc.h"
#include <bit>
#include <cstdio>
#include "../dc_bus.h"
#include "holly_texture_math.h"

#if DC_DIAG
// The debugger "Dump TA" button calls request_ta_dump with the file to write; TA_cmd then writes
// one frame's TA parse stream there, and start_render closes it.
static std::atomic<bool> g_dump_req{false};
static std::string g_dump_path;
static FILE *g_dump_f = nullptr;

#endif

#define printf_TA_parse(...)

#define CLAMP(x, low, high) ((x) < (low) ? (low) : ((x) > (high) ? (high) : (x)))

#ifndef MIN
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#endif

#ifndef MAX
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#endif

namespace DREAMCAST::HOLLY {
core::core(DREAMCAST::core *parent) :
    bus(parent)
    {
    RAM = static_cast<u8 *>(malloc(8 * 1024 * 1024));
    if (RAM) memset(RAM, 0, 8 * 1024 * 1024); // cold-boot known state: a read-before-write of VRAM (SH4
                                              // texture/FB fetch) must be deterministic, not heap garbage
    depth_buf = static_cast<f32 *>(malloc(640 * 480 * sizeof(f32)));
    if (depth_buf) memset(depth_buf, 0, 640 * 480 * sizeof(f32));
    modvol_buf = static_cast<u8 *>(malloc(640 * 480)); // per-pixel modifier-volume stencil: bit0=area, bit1=state
    if (modvol_buf) memset(modvol_buf, 0, 640 * 480);
    modvol_t_buf = static_cast<u8 *>(malloc(640 * 480));
    if (modvol_t_buf) memset(modvol_t_buf, 0, 640 * 480);
    // NTSC 480i defaults until software programs the SPG
    // from these). hcount=857/vcount=524 + interlace gives the standard ~59.94 Hz NTSC frame.
    SPG_LOAD.hcount = 857;
    SPG_LOAD.vcount = 524;
    SPG_CONTROL.interlace = 1;
    SPG_VBLANK_INT.vblank_in_line = 500;
    SPG_VBLANK_INT.vblank_out_line = 2;
    recalc_frame_timing();
}

core::~core() {
    if (RAM) free(RAM);
    RAM = nullptr;
    if (depth_buf) free(depth_buf);
    depth_buf = nullptr;
    if (modvol_buf) free(modvol_buf);
    modvol_buf = nullptr;
    if (modvol_t_buf) free(modvol_t_buf);
    modvol_t_buf = nullptr;
}


void core::reset() {
    touch_area32(0, 0x80'0000u); // VRAM keeps what was drawn
    render_happened = false;
    fb_dirty = false;
    memset(cpu_fb_pages, 0, sizeof cpu_fb_pages);
    rtt_tex_snap = nullptr;
    render_passes.clear();
    inspect_pass_sel = 0;
    hw_snap = render_snapshot_t{};
}

void core::publish_vram_pending(const u64 *pages) {
    bool any = false;
    for (u32 i = 0; i < VRAM_NPAGES / 64; ++i) {
        vram_pending_pages[i] = pages ? pages[i] : 0;
        any = any || vram_pending_pages[i];
    }
    if (any == vram_pending) return;
    vram_pending = any;
    bus->watch_vram(any);
}

void core::new_frame() {
    frame_start_cycle = bus->master_cycles;
}

static void delayed_raise_interrupt(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    th->raise_interrupt(static_cast<interruptmasks>(key), 0);
}


// True only on the async-TA worker thread. The worker owns the ta parse but must NOT raise interrupts
// (it can't touch the scheduler); the SH4-thread producer raises list-complete IRQs instead, so TA_cmd's
// END_OF_LIST raise is suppressed when this is set. Thread-local -> zero cost on SH4.
static thread_local bool t_ta_worker = false;

void core::raise_interrupt(interruptmasks irq_num, i64 delay)
{
    if (delay > 0) {
        i64 tcode = static_cast<i64>(bus->master_cycles) + delay;
        u64 key = irq_num;

        bus->scheduler.add_or_run_abs(tcode, key, this, &delayed_raise_interrupt, nullptr);
        return;
    }
#if DC_DIAG
    extern u64 g_holly_irq_cnt[3][32];
    g_holly_irq_cnt[(irq_num >> 8) & 3][irq_num & 0x1F]++;
#endif
    u32 imask = 1 << (irq_num & 0xFF);
    ///G2DTNRM
    if (irq_num & 0x100) {
        if (bus->io.SB_G2DTEXT & imask) bus->g2.dma_irq_trigger();
        if (bus->io.SB_PDTEXT & imask) pvr_dma_irq_trigger();
        bus->io.SB_ISTEXT.u |= imask;
    }
    else if (irq_num & 0x200) {
        bus->io.SB_ISTERR.u |= imask;
    }
    else {
        if (bus->io.SB_G2DTNRM & imask) bus->g2.dma_irq_trigger();
        if (bus->io.SB_PDTNRM & imask) pvr_dma_irq_trigger();
        bus->io.SB_ISTNRM.u |= imask;
    }
#ifdef SH4_IRQ_DBG
    printf(DBGC_BLUE "\nHOLLY RAISE INTTERUPT %s val:%08x SB_ISTNRM:%08x SB_ISTEXT:%08x cyc:%llu" DBGC_RST, irq_strings[irq_num & 0xFF], imask, bus->io.SB_ISTNRM.u, bus->io.SB_ISTEXT.u, sh4.clock.trace_cycles);
#endif
    recalc_interrupts();
}


void core::eval_interrupt(interruptmasks irq_num, bool is_true)
{
    if (is_true) raise_interrupt(irq_num, -1);
    else lower_interrupt(irq_num);
}

void core::lower_interrupt(interruptmasks irq_num)
{
    u32 imask = (1 << (irq_num & 0xFF)) ^ 0xFFFFFFFF;
    if (irq_num & 0x100)
        bus->io.SB_ISTEXT.u &= imask;
    else if (irq_num & 0x200)
        bus->io.SB_ISTERR.u &= imask;
    else
        bus->io.SB_ISTNRM.u &= imask;
    recalc_interrupts();
}

#if DC_DIAG
u64 g_holly_irq_cnt[3][32]{};
u64 g_render_starts = 0, g_ta_inits = 0;
#endif
#if DC_RENDLOG
static u64 g_vbl_count = 0;
#endif
void core::vblank_in()
{
    in_vblank = 1;
#if DC_RENDLOG
    g_vbl_count++;
#endif
    if (SPG_CONTROL.interlace) spg_field ^= 1; else spg_field = 0;
    {
        u32 fb_size = (FB_R_SIZE.fb_y_size + 1) * (FB_R_SIZE.fb_x_size + FB_R_SIZE.fb_modulus) * 4;
        u32 sof = (SPG_CONTROL.interlace ? FB_R_SOF2.field : FB_R_SOF1.field) << 2;
        fb_watch_lo = sof & 0x7FFFFF;
        fb_watch_hi = fb_watch_lo + fb_size;
        // No render this frame, and the CPU/DMA wrote the buffer now scanned out -- this frame, or before it was
        // flipped to (cpu_fb_pages: since the last render) -- so the display shows that VRAM directly.
        if (render_happened)
            hw_snap.fb_direct = false;
        else if ((fb_dirty || cpu_wrote_range(fb_watch_lo, fb_watch_hi)) && FB_R_CTRL.fb_enable)
            hw_snap.fb_direct = true;
        render_happened = false;
        fb_dirty = false;
        if (!render_skip) {
            // A host renderer scans VRAM out (copy_fb) for the frames that show it.
            if (host_renderer.vblank) host_renderer.vblank(host_renderer.context);
            else copy_fb();
        }
    }
    raise_interrupt(hirq_vblank_in, -1);
#if DC_DIAG
    // The raised-interrupt histogram and the render/frame rate, every 60 vblanks.
    static u32 vb = 0;
    if (++vb % 60 == 0) {
        static const char *tn[3] = {"NRM", "EXT", "ERR"};
        printf("\n[HOLLY @vb%u] interlace=%u renders/60=%llu ta_inits/60=%llu |", vb, SPG_CONTROL.interlace, g_render_starts, g_ta_inits);
        g_render_starts = 0; g_ta_inits = 0;
        for (u32 t = 0; t < 3; t++)
            for (u32 b = 0; b < 32; b++)
                if (g_holly_irq_cnt[t][b]) printf(" %s%u=%llu", tn[t], b, g_holly_irq_cnt[t][b]);
    }
#endif
}

u32 core::get_SPG_line() {
    u32 cycle_num = get_frame_cycle();
    return cycle_num / timing.cycles_per_line;
}

u32 core::get_frame_cycle() {
    return static_cast<u32>(bus->master_cycles - frame_start_cycle);
}

// Bake a light-gun aim into SPG_TRIGGER_POS. The DC's external-trigger input latches the raster H/V
// counters when the gun's photodiode sees the beam; we synthesise the same latch from the host cursor's
// guest-screen coords. H = x + active-start offset, V = y
// per field in interlace) + the display's first active line. The low bit of each is dithered every poll
// because a byte-identical re-read reads as no-signal on real HW / games. Called from the
// maple gun's GET_CONDITION, so the value is ready by the time the game reads it after the poll completes.
void core::arm_lightgun(i32 x, i32 y) {
    if (x < 0 || y < 0 || x >= 640 || y >= 480) { // off-screen: the gun sees no beam
        SPG_TRIGGER_POS = 0; // V=H=0 reads as off-screen
        return;
    }
    // H/V counter offsets to the first active pixel.
    u32 v = static_cast<u32>(y / (SPG_CONTROL.interlace ? 2 : 1)) + SPG_VBLANK_INT.vblank_out_line + 40;
    u32 h = static_cast<u32>(x) + 347;
    v ^= (lightgun_flip >> 1) & 1;
    h ^= lightgun_flip & 1;
    lightgun_flip++;
    SPG_TRIGGER_POS = ((v & 0x3FF) << 16) | (h & 0x3FF);
}


void core::vblank_out() {
    in_vblank = 0;
    raise_interrupt(hirq_vblank_out, -1);
    // TODO for TA
    //ta.list_type = HPL_none;

    if ((bus->maple.SB_MDTSEL == 1) && bus->maple.SB_MDEN) {
        bus->maple.dma_init();
    }
}

#define NI 0b1111
    static constexpr u32 IRQ_outputs[7] = {
    NI, // no interrupt
    NI, // no interrupt
    0b1101, // level 2
    NI, // no intterupt
    0b1011, // level 4
    NI, // no interrupt
    0b1001 // level 6
};
#undef NI

u64 core::read_io(u32 addr, u8 sz, bool *success) {
    addr = (addr & 0x0000FFFF) | 0x005F0000;
    // TA/PVR core registers (0x005F8000-0x005F9FFF) are 32-bit-access-only: sub-32-bit reads return 0 on
    // real HW (cf. Flycast sb_mem.cpp ReadMem_area0 "House of the Dead 2"). HL Gold (WinCE) byte-reads
    // PVR_REVISION(0x005F8004) into a HW-revision gate ((rev<<8|sb_rev) < 0x1000); returning the real
    // byte 0x11 makes the gate read "new HW" and the level-1 resource thread blocks forever (no read #58).
    if (sz != 4 && addr >= 0x005F8000 && addr <= 0x005F9FFF) return 0;
    u32 v;
    switch (addr) {
        case 0x005F74B0:
            return (0b0000 << 4) | // sys mode mass production
                        0b0100; // region north america
            case 0x005F8000: return 0x17FD11DB; // Device ID
        case 0x005F8004: return 0x11; // Revision
        case 0x005F8030: { return SPAN_SORT_CFG; }
        case 0x005F8040: { return VO_BORDER_COL.u; }
        case 0x005F8044: { return FB_R_CTRL.u; }
        case 0x005F8048: { return FB_W_CTRL.u; }
        case 0x005F804C: { return FB_W_LINESTRIDE.u; }
        case 0x005F8050: { return FB_R_SOF1.u; }
        case 0x005F8054: { return FB_R_SOF2.u; }
        case 0x005F805C: { return FB_R_SIZE.u; }
        case 0x005F8060: { return FB_W_SOF1.u; }
        case 0x005F8064: { return FB_W_SOF2.u; }
        case 0x005F8068: { return FB_X_CLIP.u; }
        case 0x005F806C: { return FB_Y_CLIP.u; }
        case 0x005F8074: { return FPU_SHAD_SCALE.u; }
        case 0x005F807C: { return FPU_PARAM_CFG.u; }
        case 0x005F8080: { return HALF_OFFSET.u; }
        case 0x005F808C: { return ISP_BACKGND_T.u; }
        case 0x005F8098: { return ISP_FEED_CFG.u; }
        case 0x005F80A0: { return SDRAM_REFRESH; }
        case 0x005F80A8: { return SDRAM_CFG; }
        case 0x005F80B0: { return FOG_COL_RAM; }
        case 0x005F80B4: { return FOG_COL_VERT.u; }
        case 0x005F80B8: { return FOG_DENSITY.u; }
        case 0x005F80BC: { return FOG_CLAMP_MAX; }
        case 0x005F80C0: { return FOG_CLAMP_MIN; }
        case 0x005F80C4: { return SPG_TRIGGER_POS; } // light-gun H/V latch
        case 0x005F80C8: { return SPG_HBLANK_INT.u; }
        case 0x005F80CC: { return SPG_VBLANK_INT.u; }
        case 0x005F80D0: { return SPG_CONTROL.u; }
        case 0x005F80D4: { return SPG_HBLANK.u; }
        case 0x005F80D8: { return SPG_LOAD.u; }
        case 0x005F80DC: { return SPG_VBLANK.u; }
        case 0x005F80E0: { return SPG_WIDTH.u; }
        case 0x005F80E4: { return TEXT_CONTROL.u; }
        case 0x005F80E8: { return VO_CONTROL.u; }
        case 0x005F80EC: { return VO_STARTX; }
        case 0x005F80F0: { return VO_STARTY.u; }
        case 0x005F80F4: { return SCALER_CTL.u; }
        case 0x005F8108: { return PAL_RAM_CTRL; }
        case 0x005F811C: { return PT_ALPHA_REF; } // punch-through alpha-test threshold
        case 0x005F810C: // SPG_STATUS read-only
            v = get_SPG_line() & 0x3FF;
            v |= (spg_field & 1) << 10; // fieldnum: interlace field. Matches Flycast.
            v |= (in_vblank) << 13; // vsync
            return v;
        case 0x005F8110: { return FB_BURSTCTRL.u; }
        case 0x005F8118: { return Y_COEFF.u; }
        case 0x005F8124: { return TA_OL_BASE.u; }
        case 0x005F8128: { return TA_ISP_BASE; }
        case 0x005F812C: { return TA_OL_LIMIT.u; }
        case 0x005F8130: { return TA_ISP_LIMIT.u; }
        case 0x005F8134: { return TA_NEXT_OPB; }
        case 0x005F8138: { return TA_ITP_CURRENT; }
        case 0x005F813C: { return TA_GLOB_TILE_CLIP.u; }
        case 0x005F8140: { return TA_ALLOC_CTRL.u; }
        case 0x005F8148: { return TA_YUV_TEX_BASE; }
        case 0x005F814C: { return TA_YUV_TEX_CTRL; }
        case 0x005F8150: { return yuv_mb; } // TA_YUV_TEX_CNT: macroblocks output so far
        case 0x005f8144: // TA_LIST_INIT
        case 0x005F8160: // TA_LIST_CONT
            return 0; // both read back 0
        case 0x005F8164: { return TA_NEXT_OPB_INIT; }
    }
    if ((addr >= 0x005F8200) && (addr <= 0x005F83FC)) {
        return FOG_TABLE[(addr - 0x005F8200) >> 2];
    }
    if ((addr >= 0x005F9000) && (addr <= 0x005F9FFC)) {
        return PALETTE_RAM[(addr - 0x005F9000) >> 2];
    }

    *success = false;
    printf("\nHOLLY read bad reg %08x(%d)", addr, sz);
    return 0;
}

    void core::recalc_interrupts() {
    u32 level2 = (bus->io.SB_IML2NRM & bus->io.SB_ISTNRM.u) & 0x3FFFFF;
    level2 |= (bus->io.SB_IML2EXT.u & bus->io.SB_ISTEXT.u);
    level2 |= (bus->io.SB_IML2ERR.u & bus->io.SB_ISTERR.u);

    u32 level4 = (bus->io.SB_IML4NRM & bus->io.SB_ISTNRM.u);
    level4 |= (bus->io.SB_IML4EXT.u & bus->io.SB_ISTEXT.u);
    level4 |= (bus->io.SB_IML4ERR.u & bus->io.SB_ISTERR.u);

    u32 level6 = (bus->io.SB_IML6NRM & bus->io.SB_ISTNRM.u);
    level6 |= (bus->io.SB_IML6EXT.u & bus->io.SB_ISTEXT.u);
    level6 |= (bus->io.SB_IML6ERR.u & bus->io.SB_ISTERR.u);

    u32 highest_level = 0;
    if (level2) highest_level = 2;
    if (level4) highest_level = 4;
    if (level6) highest_level = 6;

    if ((highest_level != 0) && (dbg.do_debug)) {
    }
    u32 lv = IRQ_outputs[highest_level];
#ifdef DCDBG_HOLLY_IRQ
    printf("\nSET HOLLY IRQ OUT LEVEL TO %d", lv);
#endif
    static u32 old_level = 0xF;
    if (old_level != lv) {
        old_level = lv;
    }
    bus->cpu.set_IRL(lv);
}

void core::soft_reset()
{
    // HOLLY SOFTRESET (0x5F8008) resets the TA's parse/FIFO state, NOT the already-parsed object
    // lists. The boot animation submits the translucent swirl AFTER START_RENDER then toggles
    // SOFTRESET; clearing poly_lists here would discard the swirl before any render sees it. The
    // lists are owned by the render that consumes them (cleared at the end of start_render).
    // Async: drain first so ta.* is safe to touch, then mirror onto the producer. SOFTRESET does NOT
    // reset first_gp (unlike TA_list_init), so leave ta_prod.first_gp alone to stay in lockstep.
    if (ta_async_on) {
        ta_q.drain();
        ta_prod.bursts_left = 0;
        ta_prod.list_type = HPL_none;
    }
    finish_modvol_group();
    ta.cmd_buffer_index = 0;
    ta.list_type = HPL_none;
    ta.vtx_list.clear();
}

void core::TA_FIFO_DMA(u32 src_addr, u32 tx_len, void *src, u32 src_len)
{
    if (tx_len == 0) {
        printf("\nHOLLY TA DMA TRANSFER SIZE 0!?");
        return;
    }
    TA_FIFO_load(src_addr & 0xFFFFFF, tx_len, bus->RAM);
    bus->cpu.dmac.channels[2].SAR = src_addr + tx_len;
    bus->cpu.dmac.channels[2].CHCR.u &= 0xFFFFFFFE;
    bus->cpu.dmac.channels[2].DMATCR = 0x00000000;

    bus->io.SB_C2DST = 0x00000000;
    bus->io.SB_C2DLEN = 0x00000000;
}

// YUV-data converter (sec. 3.8): stream YUV420/422 macroblocks from system RAM, output YUV422 texels into
// VRAM at TA_YUV_TEX_BASE (the pixel_format 3 layout sample_texture reads: even px [Y|U], odd [Y|V]).
void core::yuv_dma(u32 src_addr, u32 len) {
    const u8 *src = static_cast<u8 *>(bus->RAM);
    const u32 mb_bytes = ((TA_YUV_TEX_CTRL >> 24) & 1) ? 512u : 384u; // 420 = 384, 422 = 512
    for (u32 i = 0; i < len; i++) {
        yuv_buf[yuv_buf_len++] = src[((src_addr + i) & 0xFFFFFF)];
        if (yuv_buf_len >= mb_bytes) { yuv_emit_macroblock(); yuv_buf_len = 0; }
    }
}

// CPU/SQ path: the guest writes YUV macroblock data directly into the input FIFO (0x10800000-0x10FFFFFF)
// instead of DMAing it. Stream the written bytes (LE) through the same accumulator as yuv_dma. Rune Jade's
// Sofdec FMV feeds the converter this way; without it the writes were dropped -> no YUV_DMA irq -> hang.
void core::yuv_fifo_write(u64 val, u8 sz) {
    const u32 mb_bytes = ((TA_YUV_TEX_CTRL >> 24) & 1) ? 512u : 384u;
    for (u32 b = 0; b < sz; b++) {
        yuv_buf[yuv_buf_len++] = static_cast<u8>(val >> (b * 8));
        if (yuv_buf_len >= mb_bytes) { yuv_emit_macroblock(); yuv_buf_len = 0; }
    }
}

void core::yuv_emit_macroblock() {
    const u32 form = (TA_YUV_TEX_CTRL >> 24) & 1; // 0 = YUV420, 1 = YUV422
    const u32 u_mbs = (TA_YUV_TEX_CTRL & 0x3F) + 1; // grid width
    const u32 v_mbs = ((TA_YUV_TEX_CTRL >> 8) & 0x3F) + 1; // grid height
    const u32 tex_w = u_mbs * 16; // YUV422 texture width in pixels
    const u32 mx = yuv_mb % u_mbs, my = yuv_mb / u_mbs;
    const u32 base = TA_YUV_TEX_BASE & 0x7FFFFF;
    const u32 first = ((my * 16) * tex_w + (mx * 16)) * 2;
    const u32 last = ((my * 16 + 15) * tex_w + (mx * 16 + 15)) * 2 + 1;
    touch_linear(base + first, base + last + 1);
    for (u32 py = 0; py < 16; py++) {
        for (u32 px = 0; px < 16; px++) {
            u32 Y, U, V;
            if (form == 0) { // YUV420: U[8x8] V[8x8] then Y as four 8x8 blocks Y0/Y1/Y2/Y3 (sec. 3.8.1)
                u32 ui = (py >> 1) * 8 + (px >> 1);
                u32 yblk = ((py >> 3) * 2 + (px >> 3)) * 64; // Y0=TL, Y1=TR, Y2=BL, Y3=BR
                U = yuv_buf[ui]; V = yuv_buf[64 + ui]; Y = yuv_buf[128 + yblk + (py & 7) * 8 + (px & 7)];
            } else { // YUV422: U0 V0 Y0 Y1 U1 V1 Y2 Y3, each 8x8 (sec. 3.8.1)
                u32 h = (py >> 3) * 256, ly = py & 7, ui = ly * 8 + (px >> 1);
                U = yuv_buf[h + ui]; V = yuv_buf[h + 64 + ui]; Y = yuv_buf[h + 128 + (px >> 3) * 64 + ly * 8 + (px & 7)];
            }
            u16 texel = static_cast<u16>((Y << 8) | ((px & 1) ? V : U));
            u32 off = ((my * 16 + py) * tex_w + (mx * 16 + px)) * 2;
            cW16(RAM, (base + off) & 0x7FFFFF, texel);
        }
    }
    // Invalidate the texcache over this macroblock. The converter writes VRAM behind the CPU's back, so
    // without this the renderer keeps serving the texture it decoded before any video arrived -- an FMV
    // shows as a solid black quad on the HW renderer while the SW rasterizer (which samples VRAM live)
    // plays it fine. Bounding-box, and page granularity is 4KB anyway, so over-marking costs nothing.
    mark_vram_written((base + first) & 0x7FFFFF, last - first + 1);
    if (++yuv_mb >= u_mbs * v_mbs) { // sec. 3.8: full grid output -> reset to base + interrupt
        yuv_mb = 0;
        raise_interrupt(hirq_YUV_DMA, 200);
    }
}

void core::TA_FIFO_load(u32 src_addr, u32 tx_len, void *src)
{
#if DC_TA_PROF || DC_RENDLOG
    u64 _p0 = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
    u64 _t0 = emu_rdtsc();
    { dbg_ta_dmas++; dbg_ta_bursts += tx_len >> 5; }
#endif
    u32 bytes_tx = 0;
    auto *src_u8 = static_cast<u8 *>(src);
    for (u32 i = 0; i < tx_len; i += 32) {
        ta_bytes += 32; // render-done cost model
        if (ta_async_on) {
            ta_async_submit(src_u8 + (src_addr + i)); bytes_tx += 32;
            if ((i & 0x1FFFu) == 0x1FE0u) ta_q.publish(); // publish every 256 bursts -> worker starts on big
            continue; // DMAs before they're fully submitted (shrinks drain)
        }
        if (ta.cmd_buffer_index >= 64) {
            printf("\nWARNING TOO BIG!");
            NOGOHERE;
        }
        memcpy(ta.cmd_buffer + ta.cmd_buffer_index, src_u8 + (src_addr + i), 32);
        ta.cmd_buffer_index += 32;
        bytes_tx += 32;
        TA_cmd();
    }
    if (ta_async_on) ta_q.publish(); // make this DMA's bursts visible to the worker now (mid-frame overlap)
    if (bytes_tx < tx_len) {
        printf("\nREVISIT THIS FOOL");
        printf("\nREVISIT THIS FOOL");
        printf("\nREVISIT THIS FOOL");
        printf("\nREVISIT THIS FOOL");
        printf("\nREVISIT THIS FOOL");
        printf("\nREVISIT THIS FOOL");
    }
#if DC_TA_PROF || DC_RENDLOG
    { dbg_ta_fifo_ns += static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count()) - _p0;
                dbg_ta_tsc += emu_rdtsc() - _t0; }
#endif
}

#include "render/ta_decode.inc"

#include "render/software_raster.inc"

void core::parse_sprite() {
    auto &cp = ta.cur_poly;
    cp.isp_tsp_word.u = cR64(ta.cmd_buffer, 4);
    cp.isp_tsp_word.texture = ta.global_params.texture;
    cp.isp_tsp_word.offset = ta.global_params.offset;
    cp.isp_tsp_word.gouraud = ta.global_params.gouraud;
    cp.isp_tsp_word.uv_16bit = 1; // sprite UVs are always 16-bit
    cp.tsp_word.u = cR64(ta.cmd_buffer, 8);
    cp.tcw.normal.u = cR64(ta.cmd_buffer, 12);
    u32 base = static_cast<u32>(cR32(ta.cmd_buffer, 16)); // packed ARGB8888 sprite colour
    cp.face.a = ((base >> 24) & 0xFF) / 255.0f;
    cp.face.r = ((base >> 16) & 0xFF) / 255.0f;
    cp.face.g = ((base >> 8) & 0xFF) / 255.0f;
    cp.face.b = (base & 0xFF) / 255.0f;
}

// Sprite quad vertex: 4 corners A,B,C,D, 16-bit UVs.
// Each sprite command is one complete quad -> ingest two triangles immediately.
void core::parse_sprite_vertex() {
    f32 *f = reinterpret_cast<f32 *>(ta.cmd_buffer);
    VERTEX a{}, b{}, c{}, d{};
    a.x = f[1]; a.y = f[2]; a.z = f[3];
    b.x = f[4]; b.y = f[5]; b.z = f[6];
    c.x = f[7]; c.y = f[8]; c.z = f[9];
    d.x = f[10]; d.y = f[11];
    d.z = a.z + (c.z - b.z);
    if (ta.cur_poly.pcw.texture) {
        auto U = [&](u32 o) { u32 h = static_cast<u32>(cR32(ta.cmd_buffer, o)) & 0xFFFF0000; return *reinterpret_cast<f32 *>(&h); };
        auto V = [&](u32 o) { u32 h = static_cast<u32>(cR32(ta.cmd_buffer, o)) << 16; return *reinterpret_cast<f32 *>(&h); };
        a.u = U(0x34); a.v = V(0x34); // AU/AV at byte 0x34, BU/BV 0x38, CU/CV 0x3C
        b.u = U(0x38); b.v = V(0x38);
        c.u = U(0x3C); c.v = V(0x3C);
        d.u = a.u + (c.u - b.u);
        d.v = a.v + (c.v - b.v);
    }
    auto &fc = ta.cur_poly.face;
    for (VERTEX *v : {&a, &b, &c, &d}) { v->r = fc.r; v->g = fc.g; v->b = fc.b; v->a = fc.a; }
    ingest_quad(&a, &b, &c, &d);
}

#if DC_DIAG
void core::request_ta_dump(std::string path) {
    if (g_dump_req.load(std::memory_order_acquire)) return;
    g_dump_path = std::move(path);
    g_dump_req.store(true, std::memory_order_release);
}
#endif

void core::TA_cmd() {

    if (ta.cmd_buffer_index == 0) return;
    if (ta.cmd_buffer_index % 32 != 0) return; // All commands are 32 or 64 bytes long.


    assert(ta.cmd_buffer_index <= 64);
    PCW cmd;
    cmd.u = cR32(ta.cmd_buffer, 0);
    if (ta.cmd_buffer_index < TA_cmd_len(cmd)) return;


    PCW_paratype ptype = static_cast<PCW_paratype>(cmd.para_type);
    if ((cmd.para_type < 6) && ta.first_gp) {
        ta.first_gp = false;
        printf_TA_parse("\nTA LIST TYPE %d", cmd.list_type);
        if (cmd.list_type <= HPL_punchthru) {
            ta.list_type = cmd.list_type;
            update_poly_vertex_type();
        }
    }
    switch (cmd.para_type) {
        case 4:
        case 5:
        case 6:
            process_global_pcw(cmd);
            break;
    }
#if DC_DIAG
    {
        if (g_dump_req.load(std::memory_order_acquire) && (cmd.para_type == 4 || cmd.para_type == 5 || cmd.para_type == 7)) {
            if (!g_dump_f) {
                g_dump_f = fopen(g_dump_path.c_str(), "w");
                if (g_dump_f) fprintf(stderr, "[dc-ta-dump] writing %s\n", g_dump_path.c_str());
            }
            if (g_dump_f) {
                u32 len = TA_cmd_len(cmd);
                fprintf(g_dump_f, "\npt=%d cmd=%08x glob=%08x pk=%d vk=%d list=%d fb=(%.2f,%.2f,%.2f,%.2f) raw:",
                    cmd.para_type, cmd.u, ta.global_params.u, ta.poly_kind, ta.vertex_kind, ta.list_type,
                    ta.face_base.a, ta.face_base.r, ta.face_base.g, ta.face_base.b);
                for (u32 i = 0; i < len; i += 4) fprintf(g_dump_f, " %08x", static_cast<u32>(cR32(ta.cmd_buffer, i)));
                if (cmd.para_type == 4) {
                    u32 isp = static_cast<u32>(cR32(ta.cmd_buffer, 4));
                    if (ta.list_type == 1 || ta.list_type == 3) {
                        fprintf(g_dump_f, "  | MVHDR instr=%u pcw.vol=%u pcw.shad=%u cull=%u isp=%08x",
                            (isp >> 29) & 7, cmd.volume, cmd.shadow, (isp >> 27) & 3, isp);
                    } else {
                        fprintf(g_dump_f, "  | POLYHDR shadow=%u texture=%u col=%u depth=%u cull=%u isp=%08x",
                            cmd.shadow, cmd.texture, cmd.col_type, (isp >> 29) & 7, (isp >> 27) & 3, isp);
                    }
                } else if (cmd.para_type == 7 && (ta.list_type == 1 || ta.list_type == 3)) {
                    fprintf(g_dump_f, "  | MVTRI cur_instr=%u cur_pcw.vol=%u cur_pcw.shad=%u",
                        ta.cur_poly.isp_tsp_word.depth_compare_mode, ta.cur_poly.pcw.volume, ta.cur_poly.pcw.shadow);
                }
            }
        }
    }
#endif
    ta.cmd_buffer_index = 0;
    switch (cmd.para_type) {
        case 0: {
            printf_TA_parse("\nEND OF LIST!");
            if (!ta.vtx_list.empty()) end_parse();
            finish_modvol_group();
            ta.vtx_list.clear();
            ta.first_gp = true;
            // In async mode the SH4-thread producer already raised this IRQ (ta_producer_step); the
            // worker must not (t_ta_worker). In sync mode TA_cmd runs on the SH4 thread and raises here.
            interruptmasks irqn = ta_list_irq(ta.list_type);
            if (!t_ta_worker && irqn != hirq_render_done_video)
                raise_interrupt(irqn, 200);
            ta.list_type = HPL_none;
            return; }
        case 1: { // ctrl. user_tile_clip -- set the current User Tile Clip area
            printf_TA_parse("\nctrl. USER TILE CLIP");
            u32 xmin = *reinterpret_cast<u32 *>(&ta.cmd_buffer[0x10]) & 0x3F;
            u32 ymin = *reinterpret_cast<u32 *>(&ta.cmd_buffer[0x14]) & 0x0F;
            u32 xmax = *reinterpret_cast<u32 *>(&ta.cmd_buffer[0x18]) & 0x3F;
            u32 ymax = *reinterpret_cast<u32 *>(&ta.cmd_buffer[0x1C]) & 0x0F;
            ta.uclip_x0 = static_cast<u16>(xmin * 32);
            ta.uclip_y0 = static_cast<u16>(ymin * 32);
            ta.uclip_x1 = static_cast<u16>((xmax + 1) * 32 - 1); // inclusive of the max tile
            ta.uclip_y1 = static_cast<u16>((ymax + 1) * 32 - 1);
            return; }
        case 2:
            printf("\nctrl. OBJECT_LIST_SETUP MISSING");
            return;
        case 3:
            printf("\nctrl. RESERVED MISSING");
            return;
        case 4:
            if (ta.vtx_list.size() > 0) end_parse();
            ta.vtx_list.clear();
            printf_TA_parse("\nctrl. global polygon/modifier volume");
            ta.cur_poly.clear();
            ta.cur_poly.sprite = false;
            ta.cur_poly.pcw = cmd;
            capture_user_clip();
            if (ta.list_type == 1 || ta.list_type == 3)
                parse_mv();
            else
                parse_polygon();
            return;
        case 5:
            if (ta.vtx_list.size() > 0) end_parse();
            ta.vtx_list.clear();

            printf_TA_parse("\nctrl. sprite");
            ta.cur_poly.clear();
            ta.cur_poly.sprite = true;
            ta.cur_poly.pcw = cmd;
            capture_user_clip();
            parse_sprite();
            return;
        case 6:
            printf_TA_parse("\nctrl. global reserved MISSING");
            return;
        case 7:
            printf_TA_parse("\nctrl. vertex");
            if (ta.cur_poly.sprite) { parse_sprite_vertex(); return; }
            if (ta.list_type == 1 || ta.list_type == 3) { parse_modvol_tri(); return; }
            parse_vertex(cmd);
            if (cmd.end_of_strip) {
                end_parse();
                ta.vtx_list.clear();
            }
            return;
    }

    ta.cmd_buffer_index = 0;
}

void core::pvr_dma_init(u64 val)
{
    if (val & 1 & SB_PDEN)
        printf("\nPVR PALETTE DMA!?!?!?");
}

void core::pvr_dma_irq_trigger() {
    printf("\nPVR DMA IRQ TRIGGER!?");
}

void core::set_poly_tex(POLY &p) {
    poly_offset = p.pcw.offset;
    uclip_mode = p.user_clip_mode;
    uclip_x0 = static_cast<i32>(p.clip_x0 * hscale_xmul); uclip_y0 = p.clip_y0;
    uclip_x1 = static_cast<i32>(p.clip_x1 * hscale_xmul); uclip_y1 = p.clip_y1;
    fog_ctrl = p.tsp_word.fog_ctrl;
    fog_col = (fog_ctrl == 1) ? FOG_COL_VERT.u : FOG_COL_RAM;
    cull_mode = p.isp_tsp_word.culling_mode;
    tex_on = p.pcw.texture;
    // Historical scrub: default this poly's texel fetches to live VRAM; the captured-bytes redirect is armed
    // at the end of the function once the texture is known found. Clearing first avoids a stale range leaking
    // from the previous poly onto a non-textured or pool-miss poly. Uses the inspector's OWN redirect field
    // (not rtt_tex_snap, which the emu thread nulls every start_render -> would race this under gui_mt).
    if (inspect_hist_map) inspect_tex_ptr = nullptr;
    if (!tex_on) return;
    tex_base = p.tcw.normal.tex_addr << 3;
    tex_w = 8 << p.tsp_word.tex_u_size;
    tex_h = 8 << p.tsp_word.tex_v_size;
    // Stride-select textures store rows at TEXT_CONTROL.stride*32
    // texels regardless of tex_u_size; non-twiddled offset must step by this, not by tex_w.
    tex_row_stride = (p.tcw.normal.stride_select && p.tcw.normal.scan_order)
                   ? (TEXT_CONTROL.stride & 0x1F) * 32 : tex_w;
    tex_fmt = p.tcw.normal.pixel_format;
    tex_vq = p.tcw.normal.vq_compressed;
    tex_filter = p.tsp_word.filter_mode != 0;
    tex_clamp_u = (p.tsp_word.clamp_uv >> 1) & 1; // high bit = U, low = V
    tex_clamp_v = p.tsp_word.clamp_uv & 1;
    tex_flip_u = (p.tsp_word.flip_uv >> 1) & 1;
    tex_flip_v = p.tsp_word.flip_uv & 1;
    if (tex_fmt == 5 || tex_fmt == 6) { // Pal4/Pal8 use the palette TCW layout
        tex_pal = p.tcw.palette.pal_select;
        tex_twiddled = true;
    } else {
        tex_twiddled = (p.tcw.normal.scan_order == 0); // scan_order 0 = twiddled, 1 = non-twiddled
    }
    tex_mipmapped = p.tcw.normal.mipmapped;
    if (tex_mipmapped) { // mipmapped: square, twiddled pyramid
        tex_cb_base = tex_base; // pyramid base; codebook for VQ
        tex_mi = p.tsp_word.tex_u_size + 3; // log2 = idx into the mip-point tables
        tex_bpp = (tex_fmt == 5) ? 4 : (tex_fmt == 6) ? 8 : 16;
        set_mip_level(0);
    } else if (tex_vq) {
        tex_vq_idx_base = tex_base + VQ_CODEBOOK_SIZE;
    }
    tex_shading = p.tsp_word.tex_shading_instruction;

    // Historical scrub: point the tex_R8/tex_R16 redirect at this texture's captured bytes so it samples the
    // VRAM contents of the frame being scrubbed, not live VRAM. Resolve via the VRAM-independent texkey ->
    // captured content hash -> pool bytes (never re-fold live VRAM, which would mismatch the capture).
    if (inspect_hist_map) {
        auto mi = inspect_hist_map->find(inspect_texkey(p.tcw, p.tsp_word));
        if (mi != inspect_hist_map->end()) {
            auto pe = inspect_hist_tex->find(mi->second);
            if (pe != inspect_hist_tex->end() && !pe->second.bytes.empty()) {
                inspect_tex_ptr = pe->second.bytes.data();
                inspect_tex_lo = pe->second.vbase;
                inspect_tex_hi = pe->second.vbase + pe->second.vsize;
            }
        }
    }
}

#include "render/inspector.inc"

#include "render/submission.inc"

template void core::draw_tri<false>(VERTEX *, VERTEX *, VERTEX *);
template void core::draw_tri<true>(VERTEX *, VERTEX *, VERTEX *);
template void core::start_render<false>();
template void core::start_render<true>();

template<bool do_debug>
static void render_event(void *ptr, u64 key, u64 clock, u32 jitter) {
    core *c = static_cast<core *>(ptr);
    bool cap = c->bus->dbg.image_views.render_debug.get().image.is_visible;
    if (do_debug || cap) c->start_render<true>();
    else c->start_render<false>();
    if (::dbg.break_on_render) { ::dbg.break_on_render = false; ::dbg.do_break = true; }
}

void core::update_dma_trigger(u64 val) {
    printf("\nUPDATE HOLLY PALLETE DMA TRIGGER %lld", val);
    SB_PDTSEL = (val & 1);
}

// TA parameter double-buffering. A game ping-pongs the TA's write base against the base CORE renders
// from, so it can submit frame N+1 while N is still rendering. With a single shared list set, the part
// of N+1 submitted BEFORE the STARTRENDER for N ends up in N's render and N+1 gets the remainder --
// each frame shows a partial scene and the two alternate. Flycast keeps a POOL of contexts keyed by
// address (SetCurrentTARC(TA_OL_BASE) on list init, tactx_Pop() at start render); we keep the live set
// plus one parked set, which covers the double-buffer case games actually use. A game that never moves
// its base only ever touches the live set, so its behaviour is bit-identical to before.
void core::ta_select_param_buffer(u32 base)
{
    if (base == ta_live_base) return; // same buffer: keep accumulating
    if (ta_live_base != 0xFFFF'FFFFu) { // TA moved: park the set it was filling
        for (i32 i = 0; i < 6; i++) {
            ta_parked_lists[i].swap(ta.poly_lists[i]);
            ta_parked_mv[i].swap(ta.modvol_groups[i]);
        }
        ta_parked_base = ta_live_base;
        ta_parked_bytes = ta_bytes;
    }
    ta_bytes = 0;
    for (auto &l : ta.poly_lists) l.clear(); // fresh set for the new buffer
    for (auto &g : ta.modvol_groups) g.clear();
    ta_live_base = base;
}

// --- Object Pointer Blocks + region array -------------------------------------------------------
// Hardware: the TA allocates, per tile and per list type, an Object Pointer Block from TA_OL_BASE
// (sizes in TA_ALLOC_CTRL, tile count from TA_GLOB_TILE_CLIP), and fills it with pointers to the
// polygons covering that tile. CORE then walks the region array at REGION_BASE, and for each tile
// follows its OPB pointers. We parse geometry into flat lists instead of binning per tile (so does
// Flycast), but the BLOCK LAYOUT still matters: stamping TA_OL_BASE into each block is what lets a
// render identify which parameter buffer it was pointed at -- games double-buffer these, and picking
// the wrong one renders half a scene. Mirrors Flycast markObjectListBlocks/getTAContextAddresses.

void core::ta_region_tile_addr_and_size(u32 &addr, u32 &size) const
{
    addr = REGION_BASE;
    const bool type1 = ((FPU_PARAM_CFG.u >> 21) & 1) == 0;
    size = (type1 ? 5u : 6u) * 4;
    touch_area32(addr & 0x7FFFFC, (addr & 0x7FFFFC) + 2 * 6 * 4);
    bool empty_first = true; // a leading all-empty region entry is skipped
    for (i32 i = type1 ? 4 : 5; i > 0; i--)
        if ((static_cast<u32>(cR32(RAM, pvr_map32((addr + i * 4) & 0x7FFFFC))) & 0x8000'0000u) == 0) { empty_first = false; break; }
    if (empty_first) addr += size;
    const u32 tile = static_cast<u32>(cR32(RAM, pvr_map32(addr & 0x7FFFFC)));
    if ((tile >> 29) & 1) size = 6 * 4; // PreSort set: type-2 sized entries (WinCE)
}

void core::region_extent(u16 &w, u16 &h) const
{
    // Region array entries: bits 7-2 a tile's X, bits 13-8 its Y (32x32 pixels each), bit 31 the last.
    u32 addr = 0, size = 0;
    ta_region_tile_addr_and_size(addr, size);
    u32 x = 0, y = 0;
    for (u32 n = 0; n < 64 * 64 * 2; n++, addr += size) {
        touch_area32(addr & 0x7FFFFC, (addr & 0x7FFFFC) + 4);
        const u32 control = static_cast<u32>(cR32(RAM, pvr_map32(addr & 0x7FFFFC)));
        x = std::max(x, (control >> 2) & 63);
        y = std::max(y, (control >> 8) & 63);
        if (control >> 31) break;
    }
    w = static_cast<u16>((x + 1) * 32);
    h = static_cast<u16>((y + 1) * 32);
}

void core::ta_mark_object_list_blocks(u32 render_pass)
{
    u32 raddr = 0, tsize = 0;
    ta_region_tile_addr_and_size(raddr, tsize);
    raddr += tsize * render_pass;
    touch_area32((raddr + 4) & 0x7FFFFC, ((raddr + 4) & 0x7FFFFC) + 4);
    // If the first tile's opaque pointer is empty this buffer starts at a later list's blocks.
    const bool empty_opaque = (static_cast<u32>(cR32(RAM, pvr_map32((raddr + 4) & 0x7FFFFC))) & 0x8000'0000u) != 0;

    u32 addr = TA_OL_BASE.u;
    const u32 tiles = (TA_GLOB_TILE_CLIP.tile_y_num + 1) * (TA_GLOB_TILE_CLIP.tile_x_num + 1);
    u32 blk = ta_opb_size(TA_ALLOC_CTRL.u & 3); // opaque
    if (empty_opaque) addr += blk * tiles;
    if (blk == 0 || empty_opaque) {
        addr += ta_opb_size((TA_ALLOC_CTRL.u >> 4) & 3) * tiles; // skip opaque modvols
        blk = ta_opb_size((TA_ALLOC_CTRL.u >> 8) & 3); // translucent
        if (blk == 0) {
            addr += ta_opb_size((TA_ALLOC_CTRL.u >> 12) & 3) * tiles; // skip translucent modvols
            blk = ta_opb_size((TA_ALLOC_CTRL.u >> 16) & 3); // punch-through
            if (blk == 0) return; // every list empty
        }
    }
    touch_area32(addr & 0x7FFFFC, std::min((addr & 0x7FFFFC) + tiles * blk, 0x80'0000u));
    for (u32 t = 0; t < tiles; t++, addr += blk)
        cW32(RAM, pvr_map32(addr & 0x7FFFFC), TA_OL_BASE.u); // the tag CORE reads back
}

u32 core::ta_context_addr(u32 render_pass) const
{
    u32 raddr = 0, tsize = 0;
    ta_region_tile_addr_and_size(raddr, tsize);
    raddr += tsize * render_pass;
    touch_area32(raddr & 0x7FFFFC, (raddr & 0x7FFFFC) + 6 * 4);
    for (i32 i = 1; i <= 5; i++) { // [1..5] = OP / OP-MV / TR / TR-MV / PT pointers; bit31 = empty
        const u32 ptr = static_cast<u32>(cR32(RAM, pvr_map32((raddr + i * 4) & 0x7FFFFC)));
        if (!(ptr & 0x8000'0000u)) {
            touch_area32(ptr & 0x7FFFFC, (ptr & 0x7FFFFC) + 4);
            return static_cast<u32>(cR32(RAM, pvr_map32(ptr & 0x7FFFFC))); // the TA's tag
        }
    }
    return 0xFFFF'FFFFu;
}

void core::ta_bind_render_buffer(u32)
{
    // CORE renders the buffer the TA has FINISHED filling -- the parked one. Ordering within a vblank is
    // render-then-park, and the set parked right after a render is the complete one (opaque AND
    // translucent); the live set at render time only holds the opaque the next frame has submitted so
    // far. Binding live there loses the whole translucent list.
    // The bind is TEMPORARY (see ta_unbind_render_buffer) and the parked slot is ALWAYS invalidated
    // after use -- that is what keeps a single-buffered game correct: Sonic Adventure switches base once,
    // its parked set is consumed by the next render, and every render after that uses live as before.
    // (Do NOT skip the bind when the parked lists are empty: that leaves the slot valid forever, live is
    // never cleared, and SA's list grows without bound -- 4051 -> 39050 polys, black screen.)
    ta_render_bound = false;
    if (ta_parked_base == 0xFFFF'FFFFu) return; // nothing parked: render live, as before
    // Real key first: the region array tells us which buffer CORE was pointed at (see ta_context_addr).
    // Only when the tag is unreadable -- a game that never set the region array up the way HW expects --
    // do we fall back to "the completed set is the parked one".
    if (const u32 key = ta_context_addr(); key != 0xFFFF'FFFFu) {
        if (key == ta_live_base) return; // CORE wants what the TA is filling
        if (key != ta_parked_base) return; // neither: leave live alone
        for (i32 i = 0; i < 6; i++) {
            ta_parked_lists[i].swap(ta.poly_lists[i]);
            ta_parked_mv[i].swap(ta.modvol_groups[i]);
        }
        std::swap(ta_bytes, ta_parked_bytes);
        ta_render_bound = true;
        return;
    }
    // An EMPTY parked set is not a completed frame -- it means the base flipped before the game had
    // submitted anything (Sonic Adventure does this; its real geometry is in live). Discard it and
    // render live. Discarding rather than just skipping is essential: leaving the slot valid means live
    // is never bound, never cleared, and SA's list grows without bound (4051 -> 39050, black screen).
    bool parked_empty = true;
    for (i32 i = 0; i < 6 && parked_empty; i++) parked_empty = ta_parked_lists[i].empty();
    if (parked_empty) { ta_parked_base = 0xFFFF'FFFFu; ta_parked_bytes = 0; return; }
    for (i32 i = 0; i < 6; i++) {
        ta_parked_lists[i].swap(ta.poly_lists[i]);
        ta_parked_mv[i].swap(ta.modvol_groups[i]);
    }
    std::swap(ta_bytes, ta_parked_bytes);
    ta_render_bound = true;
}

void core::ta_unbind_render_buffer()
{
    if (!ta_render_bound) return;
    for (i32 i = 0; i < 6; i++) { // live is empty now (swapped into hw_snap + cleared): give it back
        ta_parked_lists[i].swap(ta.poly_lists[i]);
        ta_parked_mv[i].swap(ta.modvol_groups[i]);
    }
    std::swap(ta_bytes, ta_parked_bytes);
    ta_render_bound = false;
    ta_parked_base = 0xFFFF'FFFFu; // consumed
    ta_parked_bytes = 0;
}

// TA_LIST_INIT and TA_LIST_CONT (bit 31 written as 1) both reset the TA's list registration state and
// set up an OPB initial area at TA_OL_BASE. TA_LIST_INIT starts a display list: TA_NEXT_OPB loads
// TA_NEXT_OPB_INIT and TA_ITP_CURRENT loads TA_ISP_BASE. TA_LIST_CONT starts the next list input of a
// multipass display list: the game has moved TA_OL_BASE to that input's OPB initial area, and
// TA_NEXT_OPB and TA_ITP_CURRENT carry on, so its additional OPBs and ISP/TSP parameters are stored
// after the previous input's. The inputs share one ISP/TSP parameter area, so a continuation stays in
// the parameter buffer its TA_LIST_INIT selected.
void core::TA_list_init(bool continuation) {

    // Async: this resets worker-owned ta.* out of band, so drain first (worker idle, ta.* safe to touch),
    // then apply the same reset to the producer mirror at the identical stream position.
    if (ta_async_on) {
        ta_q.drain();
        ta_prod.bursts_left = 0; // resets to a parameter boundary (mirrors cmd_buffer_index = 0)
        ta_prod.list_type = HPL_none;
        ta_prod.first_gp = true;
    }
    if (continuation) {
        ta_render_pass++;
    } else {
        ta_select_param_buffer(TA_OL_BASE.u);
        ta_render_pass = 0;
        TA_NEXT_OPB = TA_NEXT_OPB_INIT;
        TA_ITP_CURRENT = TA_ISP_BASE;
    }
    ta_mark_object_list_blocks(ta_render_pass); // stamp the tag CORE reads back at STARTRENDER
    finish_modvol_group();

    ta.first_gp = true;
    ta.cmd_buffer_index = 0;
    ta.list_type = HPL_none;
    ta.cur_poly.num_vtx = 0;
    ta.uclip_x0 = ta.uclip_y0 = 0; // reset User Tile Clip to full-screen each list init
    ta.uclip_x1 = ta.uclip_y1 = 0xFFFF;
}

    void core::write_ta_fifo(u32 addr, u8 sz, u64 val, bool *success) {
    auto push32 = [&](u32 v) {
#if DC_RENDLOG
        ta_hash32(v);
#endif
        ta_bytes += 4; // render-done cost model
        if (ta_async_on) {
            // Stage into a producer-local 32-byte burst, hand off to the worker on each full burst.
            cW32(ta_stage, ta_stage_idx, v);
            ta_stage_idx += 4;
            if (ta_stage_idx == 32) {
#if DC_TA_PROF || DC_RENDLOG
                dbg_ta_wr_bursts++;
#endif
                ta_async_submit(ta_stage); ta_q.publish(); ta_stage_idx = 0;
            }
            return;
        }
        cW32(ta.cmd_buffer, ta.cmd_buffer_index, v);
        ta.cmd_buffer_index += 4;

        if ((ta.cmd_buffer_index & 0x1F) == 0) {
            TA_cmd();
        }

        assert(ta.cmd_buffer_index < sizeof(ta.cmd_buffer));
    };

    if (sz == 4) {
        push32(static_cast<u32>(val));
        return;
    }

    if (sz == 8) {
        push32(static_cast<u32>(val));
        push32(static_cast<u32>(val >> 32));
        return;
    }

    printf("\nWARN TA FIFO write size %d addr=%08x val=%08llx", sz, addr, val);
}

void core::ta_fifo_burst32(const u8 *data) {
#if DC_TA_PROF || DC_RENDLOG
    dbg_ta_sq_bursts++;
    u64 t0 = emu_rdtsc();
#endif
#if DC_RENDLOG
    for (u32 i = 0; i < 32; i += 4) { u32 v; memcpy(&v, data + i, 4); ta_hash32(v); }
#endif
    ta_bytes += 32; // render-done cost model
    if (ta_async_on) { ta_async_submit(data);
        if (++ta_sq_pub_ctr >= 32) { ta_q.publish(); ta_sq_pub_ctr = 0; } // batch: one head store per 32 SQ bursts
#if DC_TA_PROF || DC_RENDLOG
        dbg_ta_tsc += emu_rdtsc() - t0;
#endif
        return;
    }
    ta_process_burst(data);
#if DC_TA_PROF || DC_RENDLOG
    dbg_ta_tsc += emu_rdtsc() - t0;
#endif
}

// Worker-thread body (also the synchronous path): accumulate a 32-byte burst and run one TA command.
void core::ta_process_burst(const u8 *data) {
    memcpy(ta.cmd_buffer + ta.cmd_buffer_index, data, 32);
    ta.cmd_buffer_index += 32;
    TA_cmd();
    assert(ta.cmd_buffer_index < sizeof(ta.cmd_buffer));
}

// list_type -> list-complete IRQ, or hirq_render_done_video as the "no IRQ for this list" sentinel.
interruptmasks core::ta_list_irq(u32 list_type) {
    switch (list_type) {
        case HPL_opaque: return hirq_opaque_list;
        case HPL_opaque_mv: return hirq_opaque_modifier_list;
        case HPL_punchthru: return hirq_punchthru;
        case HPL_translucent: return hirq_translucent_list;
        case HPL_translucent_mv: return hirq_translucent_modifier_list;
        default: return hirq_render_done_video; // sentinel: no list-complete IRQ
    }
}

// TA_cmd_len, but resolved against the producer mirror (ta_prod) instead of the worker-owned ta.*.
u32 core::ta_prod_cmd_len(PCW cmd) {
    switch (cmd.para_type) {
        case 0: case 1: case 2: case 3: case 5: case 6: return 32;
        case 4: return poly_size(get_polygon_typenum(cmd.u & 0xFF));
        case 7:
            if (ta_prod.sprite) return 64;
            if (ta_prod.list_type == 1 || ta_prod.list_type == 3) return 64;
            return vertex_size(get_vertex_typenum(ta_prod.glob_lo8));
    }
    return 32; // garbage PCW: stay robust (don't crash the producer), worker will report the bad type
}

void core::ta_prod_reset() {
    ta_prod.bursts_left = 0;
    ta_prod.list_type = HPL_none;
    ta_prod.first_gp = true;
    ta_prod.sprite = false;
    ta_prod.glob_lo8 = 0;
}

// SH4-thread producer: track parameter boundaries as bursts are submitted and raise the list-complete
// IRQ the instant an END_OF_LIST parameter lands. Mirrors exactly the state TA_cmd/TA_cmd_len consult
// (first_gp/list_type/sprite/global low byte), so it agrees bit-for-bit with the worker's own parse.
void core::ta_producer_step(const u8 *burst32) {
    if (ta_prod.bursts_left) { ta_prod.bursts_left--; return; } // mid-parameter continuation chunk

    PCW cmd; memcpy(&cmd.u, burst32, 4); // at a boundary: this burst's first word is a real PCW
    const u32 pt = cmd.para_type;

    if (pt < 6 && ta_prod.first_gp) { // TA_cmd: first global param of a list establishes list_type
        ta_prod.first_gp = false;
        if (cmd.list_type <= HPL_punchthru) ta_prod.list_type = cmd.list_type;
    }
    if (pt == 4) { ta_prod.sprite = false; ta_prod.glob_lo8 = cmd.u & 0xFF; } // poly/MV header
    else if (pt == 5) { ta_prod.sprite = true; ta_prod.glob_lo8 = cmd.u & 0xFF; } // sprite header
    else if (pt == 6) { ta_prod.glob_lo8 = cmd.u & 0xFF; } // reserved global

    if (pt == 0) { // END_OF_LIST -- raise here, on the thread that owns the scheduler
        interruptmasks irqn = ta_list_irq(ta_prod.list_type);
        if (irqn != hirq_render_done_video) raise_interrupt(irqn, 200);
        ta_prod.list_type = HPL_none;
        ta_prod.first_gp = true;
        return; // control param is 32B -> bursts_left stays 0 (next burst is a boundary)
    }
    ta_prod.bursts_left = (ta_prod_cmd_len(cmd) >> 5) - 1;
}

void core::ta_async_submit(const u8 *burst32) {
    ta_producer_step(burst32); // detect END_OF_LIST + raise the IRQ before the worker even sees the burst
    ta_q.submit(burst32);
}

void core::set_ta_async(bool on) {
    if (on == ta_async_on) return;
    if (on) {
        ta_prod_reset();
        ta_q.start([this](const u8 *d) { t_ta_worker = true; ta_process_burst(d); });
        ta_async_on = true;
    } else {
        ta_q.drain();
        ta_async_on = false;
        ta_q.stop();
    }
}

void core::write_io(u32 addr, u8 sz, u64 val, bool *success) {

    addr = (addr & 0x0000FFFF) | 0x005F0000;
    switch (addr) {
        case 0x005F7C00: { SB_PDSTAP = (val & 0x0FFFFFE0); return; }
        case 0x005F7C04: { SB_PDSTAR = (val & 0x0FFFFFE0); return; }
        case 0x005F7C08: { SB_PDSLEN = (val & 0x00FFFFE0); return; }
        case 0x005F7C0C: { SB_PDDIR = (val & 1); return; }
        case 0x005F7C10: { update_dma_trigger(val); return; }
        case 0x005F7C14: { SB_PDEN = (val & 1); return; }
        case 0x005F7C18: { SB_PDST = (val & 1); pvr_dma_init(val); return; }
        case 0x005F7C80: { if ((val >> 16) == 0x6702) { SB_PDAPRO.u = val & 0x00007F7F; } return; }
        case 0x005F802C: REGION_BASE = val & 0x00FF'FFFC; return;
        case 0x005F8020: PARAM_BASE = val & 0x00F0'0000; return;
        case 0x005F8008:
            soft_reset();
            return;
        case 0x005F8014: {
#if DC_DIAG
            g_render_starts++;
#endif
            i64 tcode = static_cast<i64>(bus->master_cycles) + 200;
            bus->scheduler.only_add_abs(tcode, 0, this, &render_event<false>, &render_event<true>, nullptr);
            return;
        }
        case 0x005f8144: // TA_LIST_INIT
            if (val & 0x80000000) {
#if DC_DIAG
                g_ta_inits++;
#endif
                TA_list_init(false);
            }
            return;
        case 0x005f8078: // FPU_CULL_VAL
            FPU_CULL_VAL.u = val;
            return;
        case 0x005f8084: // FPU_PERP_VAL
            FPU_PERP_VAL.u = val;
            return;
        case 0x005f8088: // ISP_BACKGND_D
            ISP_BACKGND_D.u = val;
            return;

        case 0x005F8030: { SPAN_SORT_CFG = val; return; }
        case 0x005F8040: { VO_BORDER_COL.u = val & 0x01FFFFFF; return; }
        case 0x005F8044: { FB_R_CTRL.u = val & 0x00FFFF7F; recalc_frame_timing(); return; } // vclk_div affects line timing
        case 0x005F8048: { FB_W_CTRL.u = val & 0x00FFFF0F; return; }
        case 0x005F804C: { FB_W_LINESTRIDE.u = val & 0x000001FF; return; }
        case 0x005F8050: { // DC_RENDLOG: the scanout flip -- pairs renders to presents
#if DC_RENDLOG
            if ((val & 0x00FFFFFC) != FB_R_SOF1.u)
                fprintf(stderr, "[flip vbl%llu] FB_R %08x -> %08x\n", (unsigned long long)g_vbl_count,
                        FB_R_SOF1.u, val & 0x00FFFFFC);
#endif
            FB_R_SOF1.u = val & 0x00FFFFFC; return; }
        case 0x005F8054: { FB_R_SOF2.u = val & 0x00FFFFFC; return; }
        case 0x005F805C: { FB_R_SIZE.u = val & 0x3FFFFFFF; return; }
        case 0x005F8060: { FB_W_SOF1.u = val & 0x01FFFFFC; return; }
        case 0x005F8064: { FB_W_SOF2.u = val & 0x01FFFFFC; return; }
        case 0x005F8068: { FB_X_CLIP.u = val & 0x07FF07FF; x_min = FB_X_CLIP.min; x_max = FB_X_CLIP.max;
            return; }
        case 0x005F806C: { FB_Y_CLIP.u = val & 0x03FF03FF; y_min = FB_Y_CLIP.min; y_max = FB_Y_CLIP.max;
            return; }
        case 0x005F8074: { FPU_SHAD_SCALE.u = val & 0x000001FF; return; }
        case 0x005F807C: { FPU_PARAM_CFG.u = val & 0x002FFFFF; return; }
        case 0x005F8080: { HALF_OFFSET.u = val & 0x00000007; return; }
        case 0x005F808C: { ISP_BACKGND_T.u = val & 0x1FFFFFFF; return; }
        case 0x005F8098: { ISP_FEED_CFG.u = val & 0x00FFFFF9; return; }
        case 0x005F80A0: { SDRAM_REFRESH = (val & 0x000000FF); return; }
        case 0x005F80A8: { SDRAM_CFG = val; return; }
        case 0x005F80B0: { FOG_COL_RAM = val; return; }
        case 0x005F80B4: { FOG_COL_VERT.u = val & 0x00FFFFFF; return; }
        case 0x005F80B8: { FOG_DENSITY.u = val & 0x0000FFFF; return; }
        case 0x005F80BC: { FOG_CLAMP_MAX = val; return; }
        case 0x005F80C0: { FOG_CLAMP_MIN = val; return; }
        case 0x005F80C4: { SPG_TRIGGER_POS = val; return; } // light-gun H/V latch
        case 0x005F80C8: {
            u32 old = SPG_HBLANK_INT.u;
            SPG_HBLANK_INT.u = val & 0x03FF33FF;
            if (SPG_HBLANK_INT.u != old) schedule_hblank(hblank_frame_start, true);
            return;
        }
        case 0x005F80CC: { SPG_VBLANK_INT.u = val & 0x03FF03FF; recalc_frame_timing() /*; printf("\nSPG_VBLANK_INT wrote: %08llx", val)*/; return; }
        case 0x005F80D0: { SPG_CONTROL.u = val & 0x000003FF; recalc_frame_timing(); return; } // interlace affects line timing
        case 0x005F80D4: { SPG_HBLANK.u = val & 0x03FF03FF; return; }
        case 0x005F80D8: { SPG_LOAD.u = val & 0x03FF03FF; recalc_frame_timing(); return; }
        case 0x005F80DC: { SPG_VBLANK.u = val & 0x03FF03FF; return; }
        case 0x005F80E0: { SPG_WIDTH.u = val & 0xFFFFFF7F; return; }
        case 0x005F80E4: { TEXT_CONTROL.u = val & 0x00031F1F; return; }
        case 0x005F80E8: { VO_CONTROL.u = val & 0x003F01FF; return; }
        case 0x005F80EC: { VO_STARTX = (val & 0x000003FF); return; }
        case 0x005F80F0: { VO_STARTY.u = val & 0x03FF03FF; return; }
        case 0x005F80F4: { SCALER_CTL.u = val & 0x0007FFFF; return; }
        case 0x005F8000: { return; } // Device ID is read-only; ignore stray writes
        case 0x005F8108: { PAL_RAM_CTRL = val & 3; return; }
        case 0x005F811C: { PT_ALPHA_REF = val & 0xFF; return; } // punch-through alpha-test threshold
        case 0x005F8110: { FB_BURSTCTRL.u = val & 0x0007FF3F; return; }
        case 0x005F8118: { Y_COEFF.u = val & 0x0000FFFF; return; }
        case 0x005F8124: { TA_OL_BASE.u = val & 0x00FFFFE0; return; }
        case 0x005F8128: { TA_ISP_BASE = (val & 0x00FFFFFC); return; }
        case 0x005F812C: { TA_OL_LIMIT.u = val & 0x00FFFFE0; return; }
        case 0x005F8130: { TA_ISP_LIMIT.u = val & 0x00FFFFFC; return; }
        case 0x005F813C: { TA_GLOB_TILE_CLIP.u = val & 0x000F003F; return; }
        case 0x005F8140: { TA_ALLOC_CTRL.u = val & 0x00130333; return; }
        case 0x005F8148: { TA_YUV_TEX_BASE = val & 0x00FFFFF8; yuv_mb = 0; yuv_buf_len = 0; return; } // sec. 3.8: writing base resets the converter
        case 0x005F814C: { TA_YUV_TEX_CTRL = val; return; }
        case 0x005F8160: // TA_LIST_CONT
            if (val & 0x80000000) TA_list_init(true);
            return;
        case 0x005F8164: { TA_NEXT_OPB_INIT = (val & 0x00FFFFE0); return; }
    }
    if ((addr >= 0x005F8200) && (addr <= 0x005F83FC)) {
        FOG_TABLE[(addr - 0x005F8200) >> 2] = val;
        return;
    }
    if ((addr >= 0x005F9000) && (addr <= 0x005F9FFC)) {
        PALETTE_RAM[(addr - 0x005F9000) >> 2] = val;
        return;
    }

    *success = false;
    printf("\nHOLLY write bad reg %08x(%d): %08llx", addr, sz, val);
}

u64 core::schedule_frame(scheduler_callback vblankfunc, u64 cur_clock) {
    u64 frame_start = cur_clock;
    for (u32 line = 0; line < SPG_LOAD.vcount; line++) {
        if (line == SPG_VBLANK_INT.vblank_out_line) {
            bus->scheduler.only_add_abs(cur_clock, 0, bus, vblankfunc, nullptr);
        }
        if (line == SPG_VBLANK_INT.vblank_in_line) {
            bus->scheduler.only_add_abs(cur_clock, 1, bus, vblankfunc, nullptr);
        }
        cur_clock += timing.cycles_per_line;
    }
    schedule_hblank(frame_start, false);
    return cur_clock;
}

static void hblank_event(void *ptr, u64 key, u64 clock, u32 jitter) {
    static_cast<core *>(ptr)->hblank_fire();
}

// SPG_HBLANK_INT raises the HBLANK-in interrupt (SB_ISTNRM bit 5) at a programmed
// scanline. mode 0 = once per frame at line_comp_val; mode 2 = every line.
void core::schedule_hblank(u64 frame_start_clock, bool from_write) {
    if (!from_write) { hblank_frame_start = frame_start_clock; hblank_line = 0; }
    u32 mode = SPG_HBLANK_INT.hblank_int_mode;
    if ((mode != 0 && mode != 2) || !timing.cycles_per_line) return;
    u32 line = (mode == 0) ? SPG_HBLANK_INT.line_comp_val : 0;
    if (line >= SPG_LOAD.vcount) return;
    hblank_line = line;
    i64 target = static_cast<i64>(hblank_frame_start) + line * timing.cycles_per_line;
    if (from_write && target <= static_cast<i64>(bus->master_cycles)) return;
    if (hblank_still_sch) bus->scheduler.delete_if_exist(hblank_sch_id);
    hblank_sch_id = bus->scheduler.only_add_abs(target, 0, this, &hblank_event, &hblank_still_sch);
}

void core::hblank_fire() {
    raise_interrupt(hirq_hblank_in, -1);
    if (SPG_HBLANK_INT.hblank_int_mode == 2 && (hblank_line + 1) < SPG_LOAD.vcount) {
        hblank_line++;
        i64 target = static_cast<i64>(hblank_frame_start) + hblank_line * timing.cycles_per_line;
        hblank_sch_id = bus->scheduler.only_add_abs(target, 0, this, &hblank_event, &hblank_still_sch);
    }
}

void core::recalc_frame_timing() {
    // Derive the per-line / per-frame cadence from the video pixel clock the way Flycast does
    // (spg.cpp CalculateSync): line cycles = SH4_clock * (hcount+1) / pixel_clock, halved when
    // interlaced; pixel clock is the 27 MHz dot clock, halved unless FB_R_CTRL.vclk_div selects the
    // full rate. This tracks VGA (vclk_div=1, interlace=0, 480p) vs TV (vclk_div=0, interlace=1, 480i)
    // instead of assuming a fixed 59.94 Hz frame -- so the scanline counter (get_SPG_line) and the
    // hblank/vblank schedule stay correct in either mode. Re-run on any SPG_LOAD / SPG_VBLANK_INT /
    // SPG_CONTROL / FB_R_CTRL write that can change these inputs.
    if (!SPG_LOAD.hcount || !SPG_LOAD.vcount)
        return;
    u32 pixel_clock = 27'000'000u / (FB_R_CTRL.vclk_div ? 1u : 2u);
    u64 line_cycles = static_cast<u64>(CYCLES_PER_SEC) * (SPG_LOAD.hcount + 1) / pixel_clock;
    if (SPG_CONTROL.interlace)
        line_cycles /= 2;
    timing.cycles_per_line = line_cycles;
    timing.cycles_per_frame = static_cast<u64>(SPG_LOAD.vcount + 1) * line_cycles;
    timing.interrupt.vblank_in_start = SPG_VBLANK_INT.vblank_in_line * line_cycles;
    timing.interrupt.vblank_out_start = SPG_VBLANK_INT.vblank_out_line * line_cycles;
    if (display && timing.cycles_per_frame)
        display->set_fps(static_cast<f64>(CYCLES_PER_SEC) / static_cast<f64>(timing.cycles_per_frame));
}

}
