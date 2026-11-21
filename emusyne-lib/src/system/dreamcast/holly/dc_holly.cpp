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
#include "texture_math.h"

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
#include "spg.inc"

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

    u32 lv = IRQ_outputs[highest_level];
#ifdef DCDBG_HOLLY_IRQ
    printf("\nSET HOLLY IRQ OUT LEVEL TO %d", lv);
#endif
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

#include "ta_fifo.inc"

#include "yuv.inc"

#include "ta_decode.inc"

#include "render/software_raster.inc"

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

#include "pvr_dma.inc"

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

#include "render/start_render.inc"

template void core::draw_tri<false>(VERTEX *, VERTEX *, VERTEX *);
template void core::draw_tri<true>(VERTEX *, VERTEX *, VERTEX *);
template void core::sample_texture<false>(i32 tx, i32 ty, f32 *out_argb);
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

}
