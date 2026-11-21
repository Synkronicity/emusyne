#include "dc_debugger.h"
#include "dc_bus.h"

#include "helpers/multisize_memaccess.h"

#include <cstdlib>

namespace DREAMCAST {

static void render_image_view_sysinfo(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    debugger_widget_textbox *tb = &dview->options[0].textbox;
    tb->clear();
    tb->sprintf("---CPU IRQs");
    tb->sprintf("\nBL:%d  IMASK:%01x", th->cpu.regs.SR.BL, th->cpu.regs.SR.IMASK);
    tb->sprintf("\nIRQs that can trigger:");
    for (u32 i = 0; i < SH4I_NUM; i++) {
        auto &p = th->cpu.interrupt_map[i];
        if (p->priority >= th->cpu.regs.SR.IMASK) {
            tb->sprintf("\n %s  - priority:%d  INTEVT:%08x", SH4::IRQ_NAMES[p->source], p->priority, p->intevt);
        }
    }
    tb->sprintf("\n\n---HOLLY IRQs");
    for (u32 i = 0; i < 22; i++) {
        u32 bit = 1 << i;
        if ((th->sb.io.SB_IML2NRM | th->sb.io.SB_IML4NRM | th->sb.io.SB_IML6NRM) & bit) {
            tb->sprintf("\n NRM %s ", HOLLY::HIRQ_NRM_NAMES[i]);
            if (th->sb.io.SB_IML2NRM & bit) tb->sprintf("2");
            if (th->sb.io.SB_IML4NRM & bit) tb->sprintf("4");
            if (th->sb.io.SB_IML6NRM & bit) tb->sprintf("6");
        }
    }

    for (u32 i = 0; i < 22; i++) {
        u32 bit = 1 << i;
        if ((th->sb.io.SB_IML2EXT.u | th->sb.io.SB_IML4EXT.u | th->sb.io.SB_IML6EXT.u) & bit) {
            tb->sprintf("\n NRM %s ", HOLLY::HIRQ_EXT_NAMES[i]);
            if (th->sb.io.SB_IML2EXT.u & bit) tb->sprintf("2");
            if (th->sb.io.SB_IML4EXT.u & bit) tb->sprintf("4");
            if (th->sb.io.SB_IML6EXT.u & bit) tb->sprintf("6");
        }
    }
    tb->sprintf("\n\nAICA still sch: %d  next cycle:%lld  CPU paused:%d  @%lld", th->aica.timing.cpu_still_sched, static_cast<u64>(th->aica.timing.next_block_cycle), th->aica.cpu_paused, th->master_cycles);
}

static void setup_image_view_sysinfo(core *th, debugger_interface *dbgr) {
    debugger_view *dview;
    th->dbg.image_views.sysinfo = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.sysinfo.get();
    image_view *iv = &dview->image;

    iv->width = 10;
    iv->height = 10;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){0, 0};
    iv->viewport.p[1] = (ivec2){10, 10};

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_sysinfo;

    snprintf(iv->label, sizeof(iv->label), "Sys Info View");

    debugger_widgets_add_textbox(dview->options, "blah!", 1);
}

static void wf_draw_line(u32 *outbuf, i32 out_width, i32 out_height, i32 x0, i32 y0, i32 x1, i32 y1, u32 color)
{
    const i32 xmax = out_width - 1, ymax = out_height - 1;
    auto code = [&](i32 x, i32 y) -> i32 { return (x < 0 ? 1 : x > xmax ? 2 : 0) | (y < 0 ? 4 : y > ymax ? 8 : 0); };
    for (i32 c0 = code(x0, y0), c1 = code(x1, y1);;) {
        if (!(c0 | c1)) break;
        if (c0 & c1) return;
        i32 c = c0 ? c0 : c1, x = 0, y = 0;
        i64 X0 = x0, Y0 = y0, X1 = x1, Y1 = y1;
        if (c & 8) {
            x = static_cast<i32>(X0 + (X1 - X0) * (ymax - Y0) / (Y1 - Y0));
            y = ymax;
        } else if (c & 4) {
            x = static_cast<i32>(X0 - (X1 - X0) * Y0 / (Y1 - Y0));
            y = 0;
        } else if (c & 2) {
            y = static_cast<i32>(Y0 + (Y1 - Y0) * (xmax - X0) / (X1 - X0));
            x = xmax;
        } else {
            y = static_cast<i32>(Y0 - (Y1 - Y0) * X0 / (X1 - X0));
            x = 0;
        }
        if (c == c0) {
            x0 = x;
            y0 = y;
            c0 = code(x0, y0);
        } else {
            x1 = x;
            y1 = y;
            c1 = code(x1, y1);
        }
    }
    i32 dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    i32 dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    i32 err = dx + dy, e2;
    for (;;) {
        if ((x0 >= 0) && (y0 >= 0) && (x0 < out_width) && (y0 < out_height)) outbuf[(out_width * y0) + x0] = color;
        if (x0 == x1 && y0 == y1) break;
        e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

static f32 wf_dist2_pt_seg(f32 px, f32 py, f32 ax, f32 ay, f32 bx, f32 by) {
    f32 dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
    f32 t = len2 > 0.0f ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0.0f;
    t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    f32 ex = px - (ax + t * dx), ey = py - (ay + t * dy);
    return ex * ex + ey * ey;
}

static const char *wf_list_name[6] = {"Opaque", "Opaque mod", "Translucent", "Translucent mod", "Punch-through", "Sprite"};


static void render_image_view_texture(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    auto *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    for (u32 i = 0, n = out_width * iv->height; i < n; i++) outbuf[i] = 0xFF202020;

    if (dview->options.size() > 6 && dview->options[6].checkbox.value) {
        auto &rd = th->holly.render_dbg;
        if (rd.has_sel && rd.sel_poly.pcw.texture) {
            auto &p = rd.sel_poly;
            dview->options[0].textbox.clear();
            dview->options[0].textbox.sprintf("%x", p.tcw.normal.tex_addr << 3);
            dview->options[1].combobox.value = 8u << p.tsp_word.tex_u_size;
            dview->options[2].combobox.value = 8u << p.tsp_word.tex_v_size;
            u32 pf = p.tcw.normal.pixel_format;
            bool pal = (pf == 5 || pf == 6);
            dview->options[3].radiogroup.value = pf;
            dview->options[4].checkbox.value = pal ? 1 : (p.tcw.normal.scan_order == 0);
            if (dview->options.size() > 7) dview->options[7].checkbox.value = p.tcw.normal.vq_compressed;
            if (dview->options.size() > 8) dview->options[8].combobox.value = pal ? p.tcw.palette.pal_select : 0;
        }
    }

    u32 addr = static_cast<u32>(strtoul(dview->options[0].textbox.contents.ptr, nullptr, 16)) & 0x7FFFFF;
    u32 w = dview->options[1].combobox.value;
    u32 h = dview->options[2].combobox.value;
    u32 fmt = dview->options[3].radiogroup.value;
    bool twid = dview->options[4].checkbox.value != 0;
    bool show_a = dview->options[5].checkbox.value != 0;
    bool vq = dview->options.size() > 7 && dview->options[7].checkbox.value != 0;
    if (w < 8) w = 8;
    if (w > iv->width) w = iv->width;
    if (h < 8) h = 8;
    if (h > iv->height) h = iv->height;

    u32 pal = dview->options.size() > 8 ? dview->options[8].combobox.value : 0;
    auto &H = th->holly;
    u32 s_base = H.tex_base, s_w = H.tex_w, s_h = H.tex_h, s_fmt = H.tex_fmt, s_pal = H.tex_pal;
    bool s_tw = H.tex_twiddled, s_vq = H.tex_vq;
    H.tex_base = addr;
    H.tex_w = w;
    H.tex_h = h;
    H.tex_fmt = fmt;
    H.tex_twiddled = twid;
    H.tex_vq = vq;
    H.tex_pal = pal;
    auto q = [](f32 f) {
        i32 v = static_cast<i32>(f * 255.0f + 0.5f);
        return static_cast<u32>(v < 0 ? 0 : v > 255 ? 255 : v);
    };
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            f32 c[4];
            H.sample_texture<false>(static_cast<i32>(x), static_cast<i32>(y), c);
            u32 A = q(c[0]), R = q(c[1]), G = q(c[2]), B = q(c[3]);
            outbuf[y * out_width + x] = show_a ? (0xFF000000u | (A << 16) | (A << 8) | A)
                                              : (0xFF000000u | (B << 16) | (G << 8) | R);
        }
    H.tex_base = s_base;
    H.tex_w = s_w;
    H.tex_h = s_h;
    H.tex_fmt = s_fmt;
    H.tex_twiddled = s_tw;
    H.tex_vq = s_vq;
    H.tex_pal = s_pal;
}

static void setup_image_view_texture(core *th, debugger_interface *dbgr) {
    th->dbg.image_views.texture = dbgr->make_view(dview_image);
    debugger_view *dview = &th->dbg.image_views.texture.get();
    image_view *iv = &dview->image;

    iv->width = 1024;
    iv->height = 1024;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){0, 0};
    iv->viewport.p[1] = (ivec2){1024, 1024};

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_texture;

    snprintf(iv->label, sizeof(iv->label), "Texture Inspector");

    debugger_widgets_add_textbox(dview->options, "647000", 0);
    dview->options.back().textbox.editable = true;
    dview->options.back().textbox.input_max_len = 7;

    char buf[8];
    auto &wcb = debugger_widgets_add_combobox(dview->options, "W", 256, 0).combobox;
    for (u32 s = 8; s <= 1024; s <<= 1) {
        snprintf(buf, sizeof(buf), "%u", s);
        wcb.add_item(buf, s);
    }
    auto &hcb = debugger_widgets_add_combobox(dview->options, "H", 512, 1).combobox;
    for (u32 s = 8; s <= 1024; s <<= 1) {
        snprintf(buf, sizeof(buf), "%u", s);
        hcb.add_item(buf, s);
    }

    auto &frg = debugger_widgets_add_radiogroup(dview->options, "Format", 1, 2, 0).radiogroup;
    frg.add_button("1555", 0, 1);
    frg.add_button("565", 1, 1);
    frg.add_button("4444", 2, 1);
    frg.add_button("Pal4", 5, 1);
    frg.add_button("Pal8", 6, 1);

    debugger_widgets_add_checkbox(dview->options, "Twiddled", 1, 0, 0);
    debugger_widgets_add_checkbox(dview->options, "Alpha", 1, 0, 0);
    debugger_widgets_add_checkbox(dview->options, "Link to Render Inspector", 1, 1, 0);
    debugger_widgets_add_checkbox(dview->options, "VQ", 1, 0, 0);
    auto &pcb = debugger_widgets_add_combobox(dview->options, "Pal", 0, 1).combobox;
    for (u32 s = 0; s < 64; s++) {
        snprintf(buf, sizeof(buf), "%u", s);
        pcb.add_item(buf, s);
    }
}

static const char *rd_col_names[4] = {"Packed", "Floating", "Intensity1", "Intensity2"};
static const char *rd_fmt_names[8] = {"ARGB1555", "RGB565", "ARGB4444", "YUV422", "BumpMap", "Pal4", "Pal8", "Reserved"};
static const char *rd_shade_names[4] = {"Decal", "Modulate", "Decal-Alpha", "Modul-Alpha"};
static const char *rd_blend_names[8] = {"Zero", "One", "OtherCol", "InvOtherCol", "SrcAlpha", "InvSrcAlpha", "DstAlpha", "InvDstAlpha"};
static const char *rd_depth_names[8] = {"Never", "Less", "Equal", "LessEq", "Greater", "NotEq", "GreaterEq", "Always"};
static const char *rd_mv_instr_names[8] = {"Normal", "InsideLast", "OutsideLast", "Reserved3", "Reserved4", "Reserved5", "Reserved6", "Reserved7"};
static const char *rd_cull_names[4] = {"None", "Small", "Negative", "Positive"};

enum render_debug_option : size_t {
    RD_INFO, RD_PICK, RD_DISPLAY, RD_WIREFRAME, RD_LIST_START,
    RD_PREV_PASS = RD_LIST_START + 6, RD_NEXT_PASS, RD_ZOOM,
    RD_OLDEST, RD_OLDER10, RD_OLDER, RD_NEWER, RD_NEWER10, RD_LIVE,
#if DC_DIAG
    RD_DUMP_TA,
#endif
    RD_OPTION_COUNT
};

static void render_debug_pass_buttons(core *th, debugger_view *dview, HOLLY::core::render_debug_t &rd) {
    u32 npass = static_cast<u32>(th->holly.render_passes.size());
    bool changed = false;
    if (dview->options.size() > RD_PREV_PASS && dview->options[RD_PREV_PASS].button.value) {
        if (th->holly.inspect_pass_sel > 0) th->holly.inspect_pass_sel--;
        dview->options[RD_PREV_PASS].button.value = 0;
        changed = true;
    }
    if (dview->options.size() > RD_NEXT_PASS && dview->options[RD_NEXT_PASS].button.value) {
        if (npass && th->holly.inspect_pass_sel + 1 < npass) th->holly.inspect_pass_sel++;
        dview->options[RD_NEXT_PASS].button.value = 0;
        changed = true;
    }
    if (changed) {
        th->holly.inspect_gen++;
        rd.sel_snap = -1;
        rd.has_sel = false;
    }
}

static void render_debug_history_buttons(core *th, debugger_view *dview, HOLLY::core::render_debug_t &rd) {
    std::lock_guard<std::mutex> lk(th->holly.render_passes_mtx);
    const u32 n = static_cast<u32>(th->holly.inspect_history.size());
    u32 off = th->holly.inspect_history_offset, was = off;
    auto pressed = [&](size_t idx) {
        if (dview->options.size() > idx && dview->options[idx].button.value) {
            dview->options[idx].button.value = 0;
            return true;
        }
        return false;
    };
    if (n) {
        if (pressed(RD_OLDEST)) off = n - 1;
        if (pressed(RD_OLDER10)) off = (off + 10 < n) ? off + 10 : n - 1;
        if (pressed(RD_OLDER)) off = (off + 1 < n) ? off + 1 : n - 1;
        if (pressed(RD_NEWER)) off = off > 1 ? off - 1 : 0;
        if (pressed(RD_NEWER10)) off = off > 10 ? off - 10 : 0;
        if (off > n - 1) off = n - 1;
    }
    if (pressed(RD_LIVE)) {
        off = 0;
        th->holly.inspect_hold = false;
    }
    th->holly.inspect_history_offset = off;
    if (off != was) {
        th->holly.inspect_gen++;
        rd.sel_snap = -1;
        rd.has_sel = false;
    }
}

static void render_debug_info_text(core *th, debugger_view *dview, HOLLY::core::render_debug_t &rd, HOLLY::core::render_debug_t::cap_t &cap, i32 mx, i32 my) {
    debugger_widget_textbox *tb = &dview->options[RD_INFO].textbox;
    tb->clear();
    {
        u32 npass = static_cast<u32>(th->holly.render_passes.size()), sel = th->holly.inspect_pass_sel;
        if (npass) {
            u32 fa = sel < npass ? th->holly.render_passes[sel].fb_addr : 0;
            tb->sprintf("pass   : %u/%u   target=%08x%s\n", sel + 1, npass, fa, (fa & 0x0100'0000u) ? " [RTT]" : "");
        }
    }
    {
        u32 hn, hoff;
        bool hold;
        {
            std::lock_guard<std::mutex> lk(th->holly.render_passes_mtx);
            hn = static_cast<u32>(th->holly.inspect_history.size());
            hoff = th->holly.inspect_history_offset;
            hold = th->holly.inspect_hold;
        }
        if (hn) {
            if (hoff) tb->sprintf("history: -%u frame%s of %u  (held; Live to resume)\n", hoff, hoff == 1 ? "" : "s", hn);
            else if (hold) tb->sprintf("history: newest of %u  (held; Live to resume)\n", hn);
            else tb->sprintf("history: live  (%u buffered; a pick holds the frame)\n", hn);
        }
    }
    {
        static constexpr const char *write_names[8] = {
            "0555", "565", "4444", "1555", "RGB888", "0888", "ARGB8888", "reserved"
        };
        static constexpr const char *read_names[4] = {"0555", "565", "RGB888", "0888"};
        u32 wp = th->holly.FB_W_CTRL.fb_packmode & 7;
        u32 rp = th->holly.FB_R_CTRL.fb_depth & 3;
        tb->sprintf("framebuffer: write %s  dither %s | scanout %s  concat %u\n",
            write_names[wp], th->holly.FB_W_CTRL.fb_dither ? "ON" : "off",
            read_names[rp], th->holly.FB_R_CTRL.fb_concat & 7);
    }
    if (rd.sel_snap >= 0 && rd.sel_snap < static_cast<i32>(cap.snap.size())) {
        auto &p = cap.snap[rd.sel_snap];
        u8 li = rd.sel_snap < static_cast<i32>(cap.snap_list.size()) ? cap.snap_list[rd.sel_snap] : 0;
        tb->sprintf("%-7s: %s(%u)   (cursor %d,%d)", "list", li < 6 ? wf_list_name[li] : "?", li, mx, my);
        tb->sprintf("\n%-7s: %s(%u)", "color", rd_col_names[p.pcw.col_type & 3], p.pcw.col_type);
        if (p.pcw.texture) {
            tb->sprintf("\n%-7s: %s  %ux%u  %s  @%06x", "texture", rd_fmt_names[p.tcw.normal.pixel_format & 7],
                8u << p.tsp_word.tex_u_size, 8u << p.tsp_word.tex_v_size,
                p.tcw.normal.scan_order ? "non-twid" : "twiddled", p.tcw.normal.tex_addr << 3);
            tb->sprintf("\n%-7s: mip %s  vq %s", "flags", p.tcw.normal.mipmapped ? "ON" : "off", p.tcw.normal.vq_compressed ? "ON" : "off");
            tb->sprintf("\n%-7s: %s(%u)", "shading", rd_shade_names[p.tsp_word.tex_shading_instruction & 3], p.tsp_word.tex_shading_instruction);
        } else {
            tb->sprintf("\n%-7s: none", "texture");
        }
        tb->sprintf("\n%-7s: %s / %s   fog %u  clamp %u  ualpha %u  ign_a %u", "blend",
            rd_blend_names[p.tsp_word.SRC_alpha_instr & 7], rd_blend_names[p.tsp_word.DST_alpha_instr & 7],
            p.tsp_word.fog_ctrl, p.tsp_word.color_clamp, p.tsp_word.use_alpha, p.tsp_word.ignore_tex_alpha);
        if (li == 1 || li == 3) {
            u32 instr = p.isp_tsp_word.depth_compare_mode & 7;
            tb->sprintf("\n%-7s: %s(%u)  pcw.vol %u  pcw.shad %u  cull %s", "mv",
                rd_mv_instr_names[instr], instr, p.pcw.volume, p.pcw.shadow,
                rd_cull_names[p.isp_tsp_word.culling_mode & 3]);
            tb->sprintf("\n%-7s: scale %u/256  bit8 %u  raw pcw=%08x isp=%08x", "shadreg",
                th->holly.FPU_SHAD_SCALE.scale & 0xFF, th->holly.FPU_SHAD_SCALE.intensity_shadow_enable,
                p.pcw.u, p.isp_tsp_word.u);
        } else {
            tb->sprintf("\n%-7s: %s(%u)  cull %s  zwr %u  gour %u  off %u", "depth",
                rd_depth_names[p.isp_tsp_word.depth_compare_mode & 7], p.isp_tsp_word.depth_compare_mode,
                rd_cull_names[p.isp_tsp_word.culling_mode & 3], p.isp_tsp_word.z_write_disable ? 0 : 1, p.pcw.gouraud, p.pcw.offset);
        }
        tb->sprintf("\n%-7s: %s  (translucent uses %s)", "sort",
            th->holly.ISP_FEED_CFG.pre_sort_mode ? "PRE-SORT" : "auto-sort",
            th->holly.ISP_FEED_CFG.pre_sort_mode ? "per-poly depth" : "forced GEQUAL");
        tb->sprintf("\n%-7s: %u", "verts", p.num_vtx);
        for (u32 i = 0; i < p.num_vtx; i++) {
            tb->sprintf("\n  v%u  xy(%6.1f,%6.1f)  z%.4f  rgba(%.2f,%.2f,%.2f,%.2f)", i,
                p.vtx[i].x, p.vtx[i].y, p.vtx[i].z, p.vtx[i].r, p.vtx[i].g, p.vtx[i].b, p.vtx[i].a);
            tb->sprintf("  offset(%.2f,%.2f,%.2f,%.2f)",
                p.vtx[i].offset.r, p.vtx[i].offset.g, p.vtx[i].offset.b, p.vtx[i].offset.a);
            if (p.pcw.texture) tb->sprintf("  uv(%.3f,%.3f)", p.vtx[i].u, p.vtx[i].v);
        }
    } else {
        tb->sprintf("click a poly to inspect  (cursor %d,%d)", mx, my);
    }
}

static void render_image_view_render_debug(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    th->holly.inspect_seen_seq.store(th->holly.render_frame_seq, std::memory_order_relaxed);
    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    auto *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    auto &rd = th->holly.render_dbg;

#if DC_DIAG
    if (dview->options.size() > RD_DUMP_TA && dview->options[RD_DUMP_TA].button.value) {
        th->holly.request_ta_dump(th->dump_path ? th->dump_path(".txt") : "dc_tadump.txt");
        dview->options[RD_DUMP_TA].button.value = 0;
    }
#endif

    render_debug_pass_buttons(th, dview, rd);

    render_debug_history_buttons(th, dview, rd);

    static std::vector<u32> sw_scratch(640 * 480);
    static u64 last_seq = ~1ull, last_gen = ~1ull;
    if (th->holly.hw_snap.seq != last_seq || th->holly.inspect_gen != last_gen) {
        th->holly.render_inspect(sw_scratch.data());
        last_seq = th->holly.hw_snap.seq;
        last_gen = th->holly.inspect_gen;
    }
    auto &cap = rd.buf[rd.rbuf];

    u32 bg_mode = dview->options[RD_DISPLAY].radiogroup.value;
    bool sw_on = bg_mode == 0;
    bool depth_on = bg_mode == 1;
    bool wf_on = dview->options[RD_WIREFRAME].checkbox.value != 0;
    u32 pick = dview->options[RD_PICK].radiogroup.value;
    bool show_list[6];
    for (i32 li = 0; li < 6; li++)
        show_list[li] = dview->options.size() > static_cast<size_t>(RD_LIST_START + li) ? (dview->options[RD_LIST_START + li].checkbox.value != 0) : true;

    bool zoom = dview->options.size() > RD_ZOOM && dview->options[RD_ZOOM].checkbox.value != 0;
    const i32 Z = zoom ? 4 : 1;
    i32 mx = iv->mouse_x, my = iv->mouse_y;
    bool over = (mx >= 0 && mx < 640 && my >= 0 && my < 480);
    i32 vox = 0, voy = 0;
    if (zoom) {
        i32 winW = 640 / Z, winH = 480 / Z, cx = over ? mx : 320, cy = over ? my : 240;
        vox = cx * (Z - 1) / Z;
        vox = vox < 0 ? 0 : (vox > 640 - winW ? 640 - winW : vox);
        voy = cy * (Z - 1) / Z;
        voy = voy < 0 ? 0 : (voy > 480 - winH ? 480 - winH : voy);
    }
    auto WL = [&](f32 ax, f32 ay, f32 bx, f32 by, u32 col) {
        wf_draw_line(outbuf, out_width, 480, static_cast<i32>(lroundf((ax - vox) * Z)), static_cast<i32>(lroundf((ay - voy) * Z)),
                     static_cast<i32>(lroundf((bx - vox) * Z)), static_cast<i32>(lroundf((by - voy) * Z)), col);
    };

    if (depth_on) {
        f32 mxv = 1e-9f;
        for (i32 i = 0; i < 640 * 480; i++) if (th->holly.depth_buf[i] > mxv) mxv = th->holly.depth_buf[i];
        f32 inv = 255.0f / mxv;
        for (i32 oy = 0; oy < 480; oy++) for (i32 ox = 0; ox < 640; ox++) {
            i32 sx = vox + ox / Z, sy = voy + oy / Z;
            i32 g = static_cast<i32>(th->holly.depth_buf[sy * 640 + sx] * inv);
            g = g < 0 ? 0 : g > 255 ? 255 : g;
            outbuf[oy * out_width + ox] = 0xFF000000u | (static_cast<u32>(g) << 16) | (static_cast<u32>(g) << 8) | static_cast<u32>(g);
        }
    } else if (sw_on) {
        for (i32 oy = 0; oy < 480; oy++)
            for (i32 ox = 0; ox < 640; ox++)
                outbuf[oy * out_width + ox] = sw_scratch[(voy + oy / Z) * 640 + (vox + ox / Z)];
    } else {
        for (u32 i = 0, n = out_width * iv->height; i < n; i++) outbuf[i] = 0xFF000000u;
    }

    if (wf_on) {
        u32 wfcol = sw_on ? 0xFF606060u : 0xFF20FF20u;
        for (size_t k = 0; k < cap.snap.size(); k++) {
            if (k < cap.snap_list.size() && cap.snap_list[k] < 6 && !show_list[cap.snap_list[k]]) continue;
            auto &p = cap.snap[k];
            for (u32 i = 0; i < p.num_vtx; i++) {
                auto &a = p.vtx[i];
                auto &b = p.vtx[(i + 1) % p.num_vtx];
                WL(a.x, a.y, b.x, b.y, wfcol);
            }
        }
    }

    rd.hover_x = mx;
    rd.hover_y = my;
    if (over) {
        i32 cox = (mx - vox) * Z, coy = (my - voy) * Z;
        for (i32 dy = 0; dy < Z; dy++) for (i32 dx = 0; dx < Z; dx++) {
            i32 px = cox + dx, py = coy + dy;
            if (px >= 0 && px < 640 && py >= 0 && py < 480) outbuf[py * out_width + px] ^= 0x00FFFFFF;
        }
    }

    HOLLY::POLY *hover = nullptr;
    u8 hover_list = 0;
    i32 hover_idx = -1;
    if (over) {
        if (pick == 0) {
            i32 idx = (cap.pixel.size() == 640u * 480u) ? cap.pixel[my * 640 + mx] : -1;
            if (idx >= 0 && idx < static_cast<i32>(cap.snap.size()) && (cap.snap_list[idx] >= 6 || show_list[cap.snap_list[idx]])) {
                hover = &cap.snap[idx];
                hover_list = cap.snap_list[idx];
                hover_idx = idx;
            }
        } else {
            f32 best = 1e30f;
            for (size_t k = 0; k < cap.snap.size(); k++) {
                if (k < cap.snap_list.size() && cap.snap_list[k] < 6 && !show_list[cap.snap_list[k]]) continue;
                auto &p = cap.snap[k];
                for (u32 i = 0; i < p.num_vtx; i++) {
                    auto &a = p.vtx[i];
                    auto &b = p.vtx[(i + 1) % p.num_vtx];
                    f32 d = wf_dist2_pt_seg(static_cast<f32>(mx), static_cast<f32>(my), a.x, a.y, b.x, b.y);
                    if (d < best) {
                        best = d;
                        hover = &cap.snap[k];
                        hover_list = cap.snap_list[k];
                        hover_idx = static_cast<i32>(k);
                    }
                }
            }
        }
    }
    if (hover)
        for (u32 i = 0; i < hover->num_vtx; i++) {
            auto &a = hover->vtx[i];
            auto &b = hover->vtx[(i + 1) % hover->num_vtx];
            WL(a.x, a.y, b.x, b.y, 0xFFFFFF00);
        }
    auto hold_shown = [&] {
        std::lock_guard<std::mutex> lk(th->holly.render_passes_mtx);
        auto &h = th->holly.inspect_history;
        if (th->holly.inspect_hold || h.empty()) return;
        th->holly.inspect_hold = true;
        const u64 newest = h.back().id, shown = th->holly.inspect_shown_id;
        if (shown >= h.front().id && shown <= newest) th->holly.inspect_history_offset = static_cast<u32>(newest - shown);
    };
    if (over && iv->mouse_clicked && hover) {
        rd.sel_poly = *hover;
        rd.sel_list = hover_list;
        rd.has_sel = true;
        rd.sel_snap = hover_idx;
        hold_shown();
    }

    {
        static i32 stk_mx = -2, stk_my = -2, depth_idx = 0;
        if (mx != stk_mx || my != stk_my) {
            stk_mx = mx;
            stk_my = my;
            depth_idx = 0;
        }
        if (over && iv->mouse_wheel != 0.0f) {
            auto in_tri = [](i32 px, i32 py, const HOLLY::VERTEX &a, const HOLLY::VERTEX &b, const HOLLY::VERTEX &c) {
                f32 d1 = (px - b.x) * (a.y - b.y) - (a.x - b.x) * (py - b.y);
                f32 d2 = (px - c.x) * (b.y - c.y) - (b.x - c.x) * (py - c.y);
                f32 d3 = (px - a.x) * (c.y - a.y) - (c.x - a.x) * (py - a.y);
                bool neg = d1 < 0 || d2 < 0 || d3 < 0, pos = d1 > 0 || d2 > 0 || d3 > 0;
                return !(neg && pos);
            };
            std::vector<i32> stack;
            for (size_t k = 0; k < cap.snap.size(); k++) {
                if (k < cap.snap_list.size() && cap.snap_list[k] < 6 && !show_list[cap.snap_list[k]]) continue;
                auto &p = cap.snap[k];
                if (p.num_vtx >= 3 && in_tri(mx, my, p.vtx[0], p.vtx[1], p.vtx[2])) stack.push_back(static_cast<i32>(k));
            }
            std::reverse(stack.begin(), stack.end());
            if (!stack.empty()) {
                depth_idx += (iv->mouse_wheel < 0.0f) ? 1 : -1;
                depth_idx = depth_idx < 0 ? 0 : depth_idx >= static_cast<i32>(stack.size()) ? static_cast<i32>(stack.size()) - 1 : depth_idx;
                rd.sel_snap = stack[depth_idx];
                hold_shown();
            }
        }
    }

    render_debug_info_text(th, dview, rd, cap, mx, my);

    if (rd.sel_snap >= 0 && rd.sel_snap < static_cast<i32>(cap.snap.size())) {
        auto &p = cap.snap[rd.sel_snap];
        for (u32 i = 0; i < p.num_vtx; i++) {
            auto &a = p.vtx[i];
            auto &b = p.vtx[(i + 1) % p.num_vtx];
            WL(a.x, a.y, b.x, b.y, 0xFF00FFFF);
        }
    }
}

static void setup_image_view_render_debug(core *th, debugger_interface *dbgr) {
    th->dbg.image_views.render_debug = dbgr->make_view(dview_image);
    debugger_view *dview = &th->dbg.image_views.render_debug.get();
    dview->cost = DVCOST_HEAVY_PER_VIEW;
    image_view *iv = &dview->image;

    iv->width = 640;
    iv->height = 480;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){0, 0};
    iv->viewport.p[1] = (ivec2){640, 480};

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_render_debug;

    snprintf(iv->label, sizeof(iv->label), "Render Inspector");

    debugger_widgets_add_textbox(dview->options, "info", 0);
    dview->options.back().post = true;
    auto &pk = debugger_widgets_add_radiogroup(dview->options, "Pick by", 1, 0, 0).radiogroup;
    pk.add_button("Pixel", 0, 1);
    pk.add_button("Polygon", 1, 1);
    auto &ds = debugger_widgets_add_radiogroup(dview->options, "Display", 1, 0, 0).radiogroup;
    ds.add_button("Front buffer", 0, 1);
    ds.add_button("Depth buffer", 1, 1);
    ds.add_button("None", 2, 1);
    debugger_widgets_add_checkbox(dview->options, "Wireframe", 1, 1, 0);
    for (i32 li = 0; li < 6; li++) debugger_widgets_add_checkbox(dview->options, wf_list_name[li], 1, 1, li != 0);
    debugger_widgets_add_button(dview->options, "< Prev pass", 1, 0);
    debugger_widgets_add_button(dview->options, "Next pass >", 1, 1);
    debugger_widgets_add_checkbox(dview->options, "Zoom 4x", 1, 0, 0);
    debugger_widgets_add_button(dview->options, "|<", 1, 0);
    debugger_widgets_add_button(dview->options, "<<", 1, 1);
    debugger_widgets_add_button(dview->options, "<", 1, 1);
    debugger_widgets_add_button(dview->options, ">", 1, 1);
    debugger_widgets_add_button(dview->options, ">>", 1, 1);
    debugger_widgets_add_button(dview->options, "Live", 1, 1);
#if DC_DIAG
    debugger_widgets_add_button(dview->options, "Dump TA", 1, 0);
#endif
    assert(dview->options.size() == RD_OPTION_COUNT);
}

void setup_console_view(core *th, debugger_interface *dbgr)
{
    th->dbg.console_view = dbgr->make_view(dview_console);
    debugger_view *dview = &th->dbg.console_view.get();

    console_view *cv = &dview->console;

    snprintf(cv->name, sizeof(cv->name), "System Console");

    th->cpu.dbg.console = cv;
}


static void setup_dbglog(debugger_interface *dbgr, core *th) {
    cvec_ptr p = dbgr->make_view(dview_dbglog);
    debugger_view *dview = &p.get();
    dbglog_view &dv = dview->dbglog;
    th->dbg.dvptr = &dv;
    snprintf(dv.name, sizeof(dv.name), "Sega Dreamcast Event Log");
    dv.has_extra = true;

    dbglog_category_node &root = dv.get_category_root();
    root.children.reserve(10);
    dbglog_category_node &sh4 = root.add_node(dv, "SH4", nullptr, 0, 0x80FF80);
    sh4.children.reserve(10);
    sh4.add_node(dv, "Instructions", "SH4", DCD_SH4_INSTRUCTION, 0x80FF80);
    th->cpu.dbg.dvptr = &dv;
    th->cpu.dbg.dv_id = DCD_SH4_INSTRUCTION;
    th->cpu.trace.exception_id = DCD_SH4_EXCEPTION;
    th->cpu.trace.ins_id = DCD_SH4_INSTRUCTION;
    th->cpu.trace.irq_id = DCD_SH4_IRQ;
    th->cpu.trace.regread_id = DCD_SH4_REGREAD;
    th->cpu.trace.regwrite_id = DCD_SH4_REGWRITE;
    sh4.add_node(dv, "Exceptions", "Except", DCD_SH4_EXCEPTION, 0xFFFFFF);
    sh4.add_node(dv, "IRQs", "IRQ", DCD_SH4_IRQ, 0xFFFFFF);
    sh4.add_node(dv, "Register Reads", "RegRead", DCD_SH4_REGREAD, 0xFFFFFF);
    sh4.add_node(dv, "Register Writes", "RegWrite", DCD_SH4_REGWRITE, 0xFFFFFF);

    u32 dma_c = 0x5020FF;
    dbglog_category_node &bus = root.add_node(dv, "Bus", nullptr, 0, dma_c);
    bus.children.reserve(10);
    bus.add_node(dv, "Current Issue", "Issue", DCD_GENERAL, dma_c);
    bus.add_node(dv, "Console Output", "ConsleOut", DCD_BUS_CONSOLE, dma_c);
    bus.add_node(dv, "Bus Reads", "BusRd", DCD_BUS_READ, dma_c);
    bus.add_node(dv, "Bus Writes", "BusWr", DCD_BUS_WRITE, dma_c);

    dma_c = 0x5020FF;
    dbglog_category_node &g2 = root.add_node(dv, "G2", nullptr, 0, dma_c);
    g2.children.reserve(10);
    g2.add_node(dv, "DMA Start", "DMAstart", DCD_G2_DMA_START, dma_c);
    g2.add_node(dv, "DMA End", "DMAend", DCD_G2_DMA_END, dma_c);
    g2.add_node(dv, "DMA Suspend", "DMAsus", DCD_G2_DMA_SUSPEND, dma_c);
    dma_c = 0x5020FF;

    dbglog_category_node &aica = root.add_node(dv, "AICA", nullptr, 0, dma_c);
    aica.children.reserve(10);
    aica.add_node(dv, "ARM7DI Instruction", "arm.ins", DCD_AICA_ARM_INSTRUCTION, dma_c);
    aica.add_node(dv, "ARM7DI Reset", "arm.rst", DCD_AICA_ARM_RESET, dma_c);
    aica.add_node(dv, "ARM7DI Exception", "arm.exc", DCD_AICA_ARM_EXCEPTION, dma_c);
    th->aica.dbg.dvptr = &dv;
    th->aica.dbg.dv_id = 0;
    th->aica.cpu.dbg.dvptr = &dv;
    th->aica.cpu.dbg.dv_id = DCD_AICA_ARM_INSTRUCTION;
    th->aica.cpu.trace.exception_id = DCD_AICA_ARM_EXCEPTION;
    th->aica.trace.cpu_reset_id = DCD_AICA_ARM_RESET;

    dbglog_category_node &gdrom = root.add_node(dv, "GDROM", nullptr, 0, dma_c);
    gdrom.children.reserve(15);
    gdrom.add_node(dv, "General", "gdrom.gen", DCD_GDROM_GENERAL, dma_c);
    gdrom.add_node(dv, "CMD", "gdrom.cmd", DCD_GDROM_CMD_WRITE, dma_c);
    gdrom.add_node(dv, "ATA CMD", "gdrom.ata", DCD_GDROM_ATA_CMD, dma_c);
    gdrom.add_node(dv, "SPI CMD", "gdrom.spi", DCD_GDROM_SPI_PACKET, dma_c);
    gdrom.add_node(dv, "State Change", "gdrom.state", DCD_GDROM_STATE_CHANGE, dma_c);
}

static void readcpumembus(void *ptr, u32 addr, void *dest)
{
    auto *th = static_cast<core *>(ptr);
    u32 offset = 0;
    for (u32 i = 0; i < 4; i++) {
        u32 a = static_cast<u32>(th->debugger_read<4>((addr + offset) & 0x1FFF'FFFF));
        cW32(dest, offset, a);
        offset += 4;
    }
}


static void setup_memory_view(core *th, debugger_interface *dbgr) {
    th->dbg.memory = dbgr->make_view(dview_memory);
    debugger_view *dview = &th->dbg.memory.get();
    memory_view *mv = &dview->memory;
    mv->add_module("CPU Bus", 0, 8, 0, 0x1EFFFFFF, th, &readcpumembus);
}

static void create_and_bind_registers_sh4(core *th, disassembly_view *dv)
{
    u32 idx = 0;
    for (u32 i = 0; i < 16; i++) {
        cpu_reg_context *rg = &dv->cpu.regs.emplace_back();
        snprintf(rg->name, sizeof(rg->name), "R%d", i);
        rg->kind = RK_int32;
        rg->index = idx++;
    }
    static const char *sysnames[] = {"PC", "PR", "GBR", "VBR", "MACH", "MACL", "SR", "FPUL", "FPSCR", "SSR", "SPC"};
    for (auto nm : sysnames) {
        cpu_reg_context *rg = &dv->cpu.regs.emplace_back();
        snprintf(rg->name, sizeof(rg->name), "%s", nm);
        rg->kind = RK_int32;
        rg->index = idx++;
    }
#define BIND(dn, index) th->dbg.dasm_sh4. dn = &dv->cpu.regs.at(index)
    for (u32 i = 0; i < 16; i++) BIND(R[i], i);
    BIND(PC, 16);
    BIND(PR, 17);
    BIND(GBR, 18);
    BIND(VBR, 19);
    BIND(MACH, 20);
    BIND(MACL, 21);
    BIND(SR, 22);
    BIND(FPUL, 23);
    BIND(FPSCR, 24);
    BIND(SSR, 25);
    BIND(SPC, 26);
#undef BIND
}

static void fill_disassembly_view_sh4(void *ptr, disassembly_view &dview)
{
    auto *th = static_cast<core *>(ptr);
    auto &r = th->cpu.regs;
    for (u32 i = 0; i < 16; i++) th->dbg.dasm_sh4.R[i]->int32_data = r.R[i];
    th->dbg.dasm_sh4.PC->int32_data = r.PC;
    th->dbg.dasm_sh4.PR->int32_data = r.PR;
    th->dbg.dasm_sh4.GBR->int32_data = r.GBR;
    th->dbg.dasm_sh4.VBR->int32_data = r.VBR;
    th->dbg.dasm_sh4.SR->int32_data = r.SR.u;
    th->dbg.dasm_sh4.SSR->int32_data = r.SSR;
    th->dbg.dasm_sh4.SPC->int32_data = r.SPC;
    th->dbg.dasm_sh4.MACH->int32_data = r.MACH;
    th->dbg.dasm_sh4.MACL->int32_data = r.MACL;
    th->dbg.dasm_sh4.FPUL->int32_data = r.FPUL.u;
    th->dbg.dasm_sh4.FPSCR->int32_data = r.FPSCR.u;
}

static disassembly_vars get_disassembly_vars_sh4(void *ptr, disassembly_view &dv)
{
    auto *th = static_cast<core *>(ptr);
    disassembly_vars dvar;
    dvar.address_of_executing_instruction = th->cpu.regs.PC;
    dvar.current_clock_cycle = th->master_cycles;
    return dvar;
}

static void get_disassembly_sh4(void *ptr, disassembly_view &dview, disassembly_entry &entry)
{
    auto *th = static_cast<core *>(ptr);
    entry.dasm.quickempty();
    entry.ins_size_bytes = 2;
    u32 pa = entry.addr;
    if (th->cpu.regs.MMUCR.at) {
        pa = th->cpu.translate_debug(entry.addr);
        if (!pa) {
            entry.dasm.sprintf("(no TLB entry)");
            return;
        }
    }
    const u16 op = static_cast<u16>(th->debugger_read<2>(pa & ~1u));
    const auto &fpscr = th->cpu.regs.FPSCR;
    entry.dasm.sprintf("%s", SH4::disassembled[SH4_SZPR(fpscr.SZ, fpscr.PR)][op]);
}

static i32 print_addr_sh4(void *, u32 addr, char *out, size_t out_sz) {
    return snprintf(out, out_sz, "%08x", addr);
}

static void setup_sh4_disassembly(debugger_interface *dbgr, core *th)
{
    cvec_ptr<debugger_view> p = dbgr->make_view(dview_disassembly);
    debugger_view *dview = &p.get();
    disassembly_view *dv = &dview->disassembly;
    dv->mem_end = 0xFFFFFFFF;
    dv->addr_column_size = 8;
    dv->has_context = 0;
    dv->processor_name.sprintf("sh4");
    dv->gdb_arch = "sh4";
    dv->gdb_feature = "org.gnu.gdb.sh.core";

    create_and_bind_registers_sh4(th, dv);
    dv->breakpoints.bind(&th->cpu.bp);
    dv->print_addr.ptr = static_cast<void *>(th);
    dv->print_addr.func = &print_addr_sh4;
    dv->fill_view.ptr = static_cast<void *>(th);
    dv->fill_view.func = &fill_disassembly_view_sh4;
    dv->get_disassembly.ptr = static_cast<void *>(th);
    dv->get_disassembly.func = &get_disassembly_sh4;
    dv->get_disassembly_vars.ptr = static_cast<void *>(th);
    dv->get_disassembly_vars.func = &get_disassembly_vars_sh4;
}

static const char *DC_LIST_NAMES[6] = {"Opaque", "OpMV", "Translu", "TrMV", "PunchThr", "Sprite"};

static void populate_command_list_dc(debugger_interface *, debugger_view *dview, void *ptr, u32)
{
    auto *th = static_cast<core *>(ptr);
    auto &rd = th->holly.render_dbg;
    auto &cap = rd.buf[rd.rbuf];
    command_list_view &cl = dview->command_list;

    u32 n = static_cast<u32>(cap.snap.size());
    cl.category_names = DC_LIST_NAMES;
    cl.num_categories = 6;
    cl.entries.resize(n);
    cl.disabled.resize(n);

    if (cl.generation != rd.cl_gen) {
        for (u32 k = 0; k < n; k++) {
            u8 L = k < cap.snap_list.size() ? cap.snap_list[k] : 0;
            if (L >= 6) L = 0;
            u32 j = k < cap.snap_idx.size() ? cap.snap_idx[k] : 0;
            auto &dis = th->holly.inspect_disabled[L];
            if (dis.size() <= j) dis.resize(j + 1, 0);
            dis[j] = cl.disabled[k];
        }
        th->holly.inspect_gen++;
        rd.cl_gen = cl.generation;
    } else {
        for (u32 k = 0; k < n; k++) {
            u8 L = k < cap.snap_list.size() ? cap.snap_list[k] : 0;
            if (L >= 6) L = 0;
            u32 j = k < cap.snap_idx.size() ? cap.snap_idx[k] : 0;
            auto &dis = th->holly.inspect_disabled[L];
            cl.disabled[k] = (j < dis.size() && dis[j]) ? 1 : 0;
        }
    }

    if (cl.sel_index != rd.cl_sel) rd.sel_snap = cl.sel_index;
    else if (rd.sel_snap != cl.sel_index) cl.sel_index = rd.sel_snap;
    rd.cl_sel = cl.sel_index;

    for (u32 k = 0; k < n; k++) {
        u8 L = k < cap.snap_list.size() ? cap.snap_list[k] : 0;
        auto &p = cap.snap[k];
        command_list_entry &e = cl.entries[k];
        e.index = k;
        e.category = L < 6 ? L : 0;
        if (L == 1 || L == 3) {
            u32 instr = p.isp_tsp_word.depth_compare_mode & 7;
            snprintf(e.text, sizeof e.text, "mv %s%u pcw.vol%u pcw.shad%u cull%u v%u",
                rd_mv_instr_names[instr], instr, p.pcw.volume, p.pcw.shadow,
                p.isp_tsp_word.culling_mode, p.num_vtx);
        } else if (p.pcw.texture)
            snprintf(e.text, sizeof e.text, "tex fmt%u %ux%u blend%u/%u depth%u v%u",
                p.tcw.normal.pixel_format, 8u << p.tsp_word.tex_u_size, 8u << p.tsp_word.tex_v_size,
                p.tsp_word.SRC_alpha_instr, p.tsp_word.DST_alpha_instr, p.isp_tsp_word.depth_compare_mode, p.num_vtx);
        else
            snprintf(e.text, sizeof e.text, "untex blend%u/%u depth%u v%u",
                p.tsp_word.SRC_alpha_instr, p.tsp_word.DST_alpha_instr, p.isp_tsp_word.depth_compare_mode, p.num_vtx);
    }
}

static void setup_command_list_dc(core *th, debugger_interface *dbgr)
{
    th->dbg.cmd_list = dbgr->make_view(dview_command_list);
    command_list_view &cl = th->dbg.cmd_list.get().command_list;
    snprintf(cl.label, sizeof(cl.label), "Polygon Inspector");
    cl.update_func.ptr = th;
    cl.update_func.func = &populate_command_list_dc;
}

void core::setup_debugger_interface(debugger_interface &dbgr)
{
    dbg.interface = &dbgr;
    dbgr.views.reserve(15);

    dbgr.supported_by_core = true;
    dbgr.smallest_step = 1;
    dbgr.supports_step_render = true;
    setup_dbglog(&dbgr, this);
    setup_image_view_sysinfo(this, &dbgr);
    setup_image_view_texture(this, &dbgr);
    setup_image_view_render_debug(this, &dbgr);
    setup_command_list_dc(this, &dbgr);
    setup_sh4_disassembly(&dbgr, this);
    setup_memory_view(this, &dbgr);
}

}
