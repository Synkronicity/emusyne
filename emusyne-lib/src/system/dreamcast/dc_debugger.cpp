#include "dc_debugger.h"
#include "dc_bus.h"

#include "helpers/multisize_memaccess.h"

#include <cstdlib>

namespace DREAMCAST {

static void render_image_view_sysinfo(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    debugger_widget_textbox *textbox = &dview->options[0].textbox;
    textbox->clear();
    textbox->sprintf("---CPU IRQs");
    textbox->sprintf("\nBL:%d  IMASK:%01x", th->cpu.regs.SR.BL, th->cpu.regs.SR.IMASK);
    textbox->sprintf("\nIRQs that can trigger:");
    for (u32 i = 0; i < SH4I_NUM; i++) {
        auto &irq = th->cpu.interrupt_map[i];
        if (irq->priority >= th->cpu.regs.SR.IMASK) {
            textbox->sprintf("\n %s  - priority:%d  INTEVT:%08x", SH4::IRQ_NAMES[irq->source], irq->priority, irq->intevt);
        }
    }
    textbox->sprintf("\n\n---HOLLY IRQs");
    for (u32 i = 0; i < 22; i++) {
        u32 bit = 1 << i;
        if ((th->sb.io.SB_IML2NRM | th->sb.io.SB_IML4NRM | th->sb.io.SB_IML6NRM) & bit) {
            textbox->sprintf("\n NRM %s ", HOLLY::HIRQ_NRM_NAMES[i]);
            if (th->sb.io.SB_IML2NRM & bit) textbox->sprintf("2");
            if (th->sb.io.SB_IML4NRM & bit) textbox->sprintf("4");
            if (th->sb.io.SB_IML6NRM & bit) textbox->sprintf("6");
        }
    }

    for (u32 i = 0; i < 22; i++) {
        u32 bit = 1 << i;
        if ((th->sb.io.SB_IML2EXT.u | th->sb.io.SB_IML4EXT.u | th->sb.io.SB_IML6EXT.u) & bit) {
            textbox->sprintf("\n NRM %s ", HOLLY::HIRQ_EXT_NAMES[i]);
            if (th->sb.io.SB_IML2EXT.u & bit) textbox->sprintf("2");
            if (th->sb.io.SB_IML4EXT.u & bit) textbox->sprintf("4");
            if (th->sb.io.SB_IML6EXT.u & bit) textbox->sprintf("6");
        }
    }
    textbox->sprintf("\n\nAICA still sch: %d  next cycle:%lld  CPU paused:%d  @%lld", th->aica.timing.cpu_still_sched, static_cast<u64>(th->aica.timing.next_block_cycle), th->aica.cpu_paused, th->master_cycles);
}

static void setup_image_view_sysinfo(core *th, debugger_interface *dbgr) {
    debugger_view *dview;
    th->dbg.image_views.sysinfo = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.sysinfo.get();
    image_view *image = &dview->image;

    image->width = 10;
    image->height = 10;
    image->viewport.exists = true;
    image->viewport.enabled = true;
    image->viewport.p[0] = (ivec2){0, 0};
    image->viewport.p[1] = (ivec2){10, 10};

    image->update_func.ptr = th;
    image->update_func.func = &render_image_view_sysinfo;

    snprintf(image->label, sizeof(image->label), "Sys Info View");

    debugger_widgets_add_textbox(dview->options, "blah!", 1);
}

static void wf_draw_line(u32 *outbuf, i32 out_width, i32 out_height, i32 x0, i32 y0, i32 x1, i32 y1, u32 color)
{
    const i32 xmax = out_width - 1, ymax = out_height - 1;
    auto outcode = [&](i32 x, i32 y) -> i32 { return (x < 0 ? 1 : x > xmax ? 2 : 0) | (y < 0 ? 4 : y > ymax ? 8 : 0); };
    for (i32 outcode0 = outcode(x0, y0), outcode1 = outcode(x1, y1);;) {
        if (!(outcode0 | outcode1)) break;
        if (outcode0 & outcode1) return;
        i32 outside = outcode0 ? outcode0 : outcode1, x = 0, y = 0;
        i64 X0 = x0, Y0 = y0, X1 = x1, Y1 = y1;
        if (outside & 8) {
            x = static_cast<i32>(X0 + (X1 - X0) * (ymax - Y0) / (Y1 - Y0));
            y = ymax;
        } else if (outside & 4) {
            x = static_cast<i32>(X0 - (X1 - X0) * Y0 / (Y1 - Y0));
            y = 0;
        } else if (outside & 2) {
            y = static_cast<i32>(Y0 + (Y1 - Y0) * (xmax - X0) / (X1 - X0));
            x = xmax;
        } else {
            y = static_cast<i32>(Y0 - (Y1 - Y0) * X0 / (X1 - X0));
            x = 0;
        }
        if (outside == outcode0) {
            x0 = x;
            y0 = y;
            outcode0 = outcode(x0, y0);
        } else {
            x1 = x;
            y1 = y;
            outcode1 = outcode(x1, y1);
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
    image_view *image = &dview->image;
    image->draw_which_buf ^= 1;
    auto *outbuf = static_cast<u32 *>(image->img_buf[image->draw_which_buf].ptr);
    for (u32 i = 0, n = out_width * image->height; i < n; i++) outbuf[i] = 0xFF202020;

    if (dview->options.size() > 6 && dview->options[6].checkbox.value) {
        auto &render_debug = th->holly.render_dbg;
        if (render_debug.has_sel && render_debug.sel_poly.pcw.texture) {
            auto &poly = render_debug.sel_poly;
            dview->options[0].textbox.clear();
            dview->options[0].textbox.sprintf("%x", poly.tcw.normal.tex_addr << 3);
            dview->options[1].combobox.value = 8u << poly.tsp_word.tex_u_size;
            dview->options[2].combobox.value = 8u << poly.tsp_word.tex_v_size;
            u32 pixel_format = poly.tcw.normal.pixel_format;
            bool paletted = (pixel_format == 5 || pixel_format == 6);
            dview->options[3].radiogroup.value = pixel_format;
            dview->options[4].checkbox.value = paletted ? 1 : (poly.tcw.normal.scan_order == 0);
            if (dview->options.size() > 7) dview->options[7].checkbox.value = poly.tcw.normal.vq_compressed;
            if (dview->options.size() > 8) dview->options[8].combobox.value = paletted ? poly.tcw.palette.pal_select : 0;
        }
    }

    u32 addr = static_cast<u32>(strtoul(dview->options[0].textbox.contents.ptr, nullptr, 16)) & 0x7FFFFF;
    u32 width = dview->options[1].combobox.value;
    u32 height = dview->options[2].combobox.value;
    u32 format = dview->options[3].radiogroup.value;
    bool twiddled = dview->options[4].checkbox.value != 0;
    bool show_alpha = dview->options[5].checkbox.value != 0;
    bool vq = dview->options.size() > 7 && dview->options[7].checkbox.value != 0;
    if (width < 8) width = 8;
    if (width > image->width) width = image->width;
    if (height < 8) height = 8;
    if (height > image->height) height = image->height;

    u32 palette = dview->options.size() > 8 ? dview->options[8].combobox.value : 0;
    auto &holly = th->holly;
    u32 saved_base = holly.tex_base, saved_width = holly.tex_w, saved_height = holly.tex_h, saved_format = holly.tex_fmt, saved_palette = holly.tex_pal;
    bool saved_twiddled = holly.tex_twiddled, saved_vq = holly.tex_vq;
    holly.tex_base = addr;
    holly.tex_w = width;
    holly.tex_h = height;
    holly.tex_fmt = format;
    holly.tex_twiddled = twiddled;
    holly.tex_vq = vq;
    holly.tex_pal = palette;
    auto to_byte = [](f32 value) {
        i32 scaled = static_cast<i32>(value * 255.0f + 0.5f);
        return static_cast<u32>(scaled < 0 ? 0 : scaled > 255 ? 255 : scaled);
    };
    for (u32 y = 0; y < height; y++)
        for (u32 x = 0; x < width; x++) {
            f32 argb[4];
            holly.sample_texture<false>(static_cast<i32>(x), static_cast<i32>(y), argb);
            u32 A = to_byte(argb[0]), R = to_byte(argb[1]), G = to_byte(argb[2]), B = to_byte(argb[3]);
            outbuf[y * out_width + x] = show_alpha ? (0xFF000000u | (A << 16) | (A << 8) | A)
                                              : (0xFF000000u | (B << 16) | (G << 8) | R);
        }
    holly.tex_base = saved_base;
    holly.tex_w = saved_width;
    holly.tex_h = saved_height;
    holly.tex_fmt = saved_format;
    holly.tex_twiddled = saved_twiddled;
    holly.tex_vq = saved_vq;
    holly.tex_pal = saved_palette;
}

static void setup_image_view_texture(core *th, debugger_interface *dbgr) {
    th->dbg.image_views.texture = dbgr->make_view(dview_image);
    debugger_view *dview = &th->dbg.image_views.texture.get();
    image_view *image = &dview->image;

    image->width = 1024;
    image->height = 1024;
    image->viewport.exists = true;
    image->viewport.enabled = true;
    image->viewport.p[0] = (ivec2){0, 0};
    image->viewport.p[1] = (ivec2){1024, 1024};

    image->update_func.ptr = th;
    image->update_func.func = &render_image_view_texture;

    snprintf(image->label, sizeof(image->label), "Texture Inspector");

    debugger_widgets_add_textbox(dview->options, "647000", 0);
    dview->options.back().textbox.editable = true;
    dview->options.back().textbox.input_max_len = 7;

    char buf[8];
    auto &width_box = debugger_widgets_add_combobox(dview->options, "W", 256, 0).combobox;
    for (u32 s = 8; s <= 1024; s <<= 1) {
        snprintf(buf, sizeof(buf), "%u", s);
        width_box.add_item(buf, s);
    }
    auto &height_box = debugger_widgets_add_combobox(dview->options, "H", 512, 1).combobox;
    for (u32 s = 8; s <= 1024; s <<= 1) {
        snprintf(buf, sizeof(buf), "%u", s);
        height_box.add_item(buf, s);
    }

    auto &format_group = debugger_widgets_add_radiogroup(dview->options, "Format", 1, 2, 0).radiogroup;
    format_group.add_button("1555", 0, 1);
    format_group.add_button("565", 1, 1);
    format_group.add_button("4444", 2, 1);
    format_group.add_button("Pal4", 5, 1);
    format_group.add_button("Pal8", 6, 1);

    debugger_widgets_add_checkbox(dview->options, "Twiddled", 1, 0, 0);
    debugger_widgets_add_checkbox(dview->options, "Alpha", 1, 0, 0);
    debugger_widgets_add_checkbox(dview->options, "Link to Render Inspector", 1, 1, 0);
    debugger_widgets_add_checkbox(dview->options, "VQ", 1, 0, 0);
    auto &palette_box = debugger_widgets_add_combobox(dview->options, "Pal", 0, 1).combobox;
    for (u32 s = 0; s < 64; s++) {
        snprintf(buf, sizeof(buf), "%u", s);
        palette_box.add_item(buf, s);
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

static void render_debug_pass_buttons(core *th, debugger_view *dview, HOLLY::core::render_debug_t &render_debug) {
    u32 pass_count = static_cast<u32>(th->holly.render_passes.size());
    bool changed = false;
    if (dview->options.size() > RD_PREV_PASS && dview->options[RD_PREV_PASS].button.value) {
        if (th->holly.inspect_pass_sel > 0) th->holly.inspect_pass_sel--;
        dview->options[RD_PREV_PASS].button.value = 0;
        changed = true;
    }
    if (dview->options.size() > RD_NEXT_PASS && dview->options[RD_NEXT_PASS].button.value) {
        if (pass_count && th->holly.inspect_pass_sel + 1 < pass_count) th->holly.inspect_pass_sel++;
        dview->options[RD_NEXT_PASS].button.value = 0;
        changed = true;
    }
    if (changed) {
        th->holly.inspect_gen++;
        render_debug.sel_snap = -1;
        render_debug.has_sel = false;
    }
}

static void render_debug_history_buttons(core *th, debugger_view *dview, HOLLY::core::render_debug_t &render_debug) {
    std::lock_guard<std::mutex> lock(th->holly.render_passes_mtx);
    const u32 history_size = static_cast<u32>(th->holly.inspect_history.size());
    u32 offset = th->holly.inspect_history_offset, old_offset = offset;
    auto pressed = [&](size_t idx) {
        if (dview->options.size() > idx && dview->options[idx].button.value) {
            dview->options[idx].button.value = 0;
            return true;
        }
        return false;
    };
    if (history_size) {
        if (pressed(RD_OLDEST)) offset = history_size - 1;
        if (pressed(RD_OLDER10)) offset = (offset + 10 < history_size) ? offset + 10 : history_size - 1;
        if (pressed(RD_OLDER)) offset = (offset + 1 < history_size) ? offset + 1 : history_size - 1;
        if (pressed(RD_NEWER)) offset = offset > 1 ? offset - 1 : 0;
        if (pressed(RD_NEWER10)) offset = offset > 10 ? offset - 10 : 0;
        if (offset > history_size - 1) offset = history_size - 1;
    }
    if (pressed(RD_LIVE)) {
        offset = 0;
        th->holly.inspect_hold = false;
    }
    th->holly.inspect_history_offset = offset;
    if (offset != old_offset) {
        th->holly.inspect_gen++;
        render_debug.sel_snap = -1;
        render_debug.has_sel = false;
    }
}

static void render_debug_info_text(core *th, debugger_view *dview, HOLLY::core::render_debug_t &render_debug, HOLLY::core::render_debug_t::cap_t &cap, i32 mouse_x, i32 mouse_y) {
    debugger_widget_textbox *textbox = &dview->options[RD_INFO].textbox;
    textbox->clear();
    {
        u32 pass_count = static_cast<u32>(th->holly.render_passes.size()), selected = th->holly.inspect_pass_sel;
        if (pass_count) {
            u32 fb_addr = selected < pass_count ? th->holly.render_passes[selected].fb_addr : 0;
            textbox->sprintf("pass   : %u/%u   target=%08x%s\n", selected + 1, pass_count, fb_addr, (fb_addr & 0x0100'0000u) ? " [RTT]" : "");
        }
    }
    {
        u32 history_size, history_offset;
        bool hold;
        {
            std::lock_guard<std::mutex> lock(th->holly.render_passes_mtx);
            history_size = static_cast<u32>(th->holly.inspect_history.size());
            history_offset = th->holly.inspect_history_offset;
            hold = th->holly.inspect_hold;
        }
        if (history_size) {
            if (history_offset) textbox->sprintf("history: -%u frame%s of %u  (held; Live to resume)\n", history_offset, history_offset == 1 ? "" : "s", history_size);
            else if (hold) textbox->sprintf("history: newest of %u  (held; Live to resume)\n", history_size);
            else textbox->sprintf("history: live  (%u buffered; a pick holds the frame)\n", history_size);
        }
    }
    {
        static constexpr const char *write_names[8] = {
            "0555", "565", "4444", "1555", "RGB888", "0888", "ARGB8888", "reserved"
        };
        static constexpr const char *read_names[4] = {"0555", "565", "RGB888", "0888"};
        u32 write_mode = th->holly.FB_W_CTRL.fb_packmode & 7;
        u32 read_mode = th->holly.FB_R_CTRL.fb_depth & 3;
        textbox->sprintf("framebuffer: write %s  dither %s | scanout %s  concat %u\n",
            write_names[write_mode], th->holly.FB_W_CTRL.fb_dither ? "ON" : "off",
            read_names[read_mode], th->holly.FB_R_CTRL.fb_concat & 7);
    }
    if (render_debug.sel_snap >= 0 && render_debug.sel_snap < static_cast<i32>(cap.snap.size())) {
        auto &poly = cap.snap[render_debug.sel_snap];
        u8 list_type = render_debug.sel_snap < static_cast<i32>(cap.snap_list.size()) ? cap.snap_list[render_debug.sel_snap] : 0;
        textbox->sprintf("%-7s: %s(%u)   (cursor %d,%d)", "list", list_type < 6 ? wf_list_name[list_type] : "?", list_type, mouse_x, mouse_y);
        textbox->sprintf("\n%-7s: %s(%u)", "color", rd_col_names[poly.pcw.col_type & 3], poly.pcw.col_type);
        if (poly.pcw.texture) {
            textbox->sprintf("\n%-7s: %s  %ux%u  %s  @%06x", "texture", rd_fmt_names[poly.tcw.normal.pixel_format & 7],
                8u << poly.tsp_word.tex_u_size, 8u << poly.tsp_word.tex_v_size,
                poly.tcw.normal.scan_order ? "non-twid" : "twiddled", poly.tcw.normal.tex_addr << 3);
            textbox->sprintf("\n%-7s: mip %s  vq %s", "flags", poly.tcw.normal.mipmapped ? "ON" : "off", poly.tcw.normal.vq_compressed ? "ON" : "off");
            textbox->sprintf("\n%-7s: %s(%u)", "shading", rd_shade_names[poly.tsp_word.tex_shading_instruction & 3], poly.tsp_word.tex_shading_instruction);
        } else {
            textbox->sprintf("\n%-7s: none", "texture");
        }
        textbox->sprintf("\n%-7s: %s / %s   fog %u  clamp %u  ualpha %u  ign_a %u", "blend",
            rd_blend_names[poly.tsp_word.SRC_alpha_instr & 7], rd_blend_names[poly.tsp_word.DST_alpha_instr & 7],
            poly.tsp_word.fog_ctrl, poly.tsp_word.color_clamp, poly.tsp_word.use_alpha, poly.tsp_word.ignore_tex_alpha);
        if (list_type == 1 || list_type == 3) {
            u32 instr = poly.isp_tsp_word.depth_compare_mode & 7;
            textbox->sprintf("\n%-7s: %s(%u)  pcw.vol %u  pcw.shad %u  cull %s", "mv",
                rd_mv_instr_names[instr], instr, poly.pcw.volume, poly.pcw.shadow,
                rd_cull_names[poly.isp_tsp_word.culling_mode & 3]);
            textbox->sprintf("\n%-7s: scale %u/256  bit8 %u  raw pcw=%08x isp=%08x", "shadreg",
                th->holly.FPU_SHAD_SCALE.scale & 0xFF, th->holly.FPU_SHAD_SCALE.intensity_shadow_enable,
                poly.pcw.u, poly.isp_tsp_word.u);
        } else {
            textbox->sprintf("\n%-7s: %s(%u)  cull %s  zwr %u  gour %u  off %u", "depth",
                rd_depth_names[poly.isp_tsp_word.depth_compare_mode & 7], poly.isp_tsp_word.depth_compare_mode,
                rd_cull_names[poly.isp_tsp_word.culling_mode & 3], poly.isp_tsp_word.z_write_disable ? 0 : 1, poly.pcw.gouraud, poly.pcw.offset);
        }
        textbox->sprintf("\n%-7s: %s  (translucent uses %s)", "sort",
            th->holly.ISP_FEED_CFG.pre_sort_mode ? "PRE-SORT" : "auto-sort",
            th->holly.ISP_FEED_CFG.pre_sort_mode ? "per-poly depth" : "forced GEQUAL");
        textbox->sprintf("\n%-7s: %u", "verts", poly.num_vtx);
        for (u32 i = 0; i < poly.num_vtx; i++) {
            textbox->sprintf("\n  v%u  xy(%6.1f,%6.1f)  z%.4f  rgba(%.2f,%.2f,%.2f,%.2f)", i,
                poly.vtx[i].x, poly.vtx[i].y, poly.vtx[i].z, poly.vtx[i].r, poly.vtx[i].g, poly.vtx[i].b, poly.vtx[i].a);
            textbox->sprintf("  offset(%.2f,%.2f,%.2f,%.2f)",
                poly.vtx[i].offset.r, poly.vtx[i].offset.g, poly.vtx[i].offset.b, poly.vtx[i].offset.a);
            if (poly.pcw.texture) textbox->sprintf("  uv(%.3f,%.3f)", poly.vtx[i].u, poly.vtx[i].v);
        }
    } else {
        textbox->sprintf("click a poly to inspect  (cursor %d,%d)", mouse_x, mouse_y);
    }
}

static void render_image_view_render_debug(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    th->holly.inspect_seen_seq.store(th->holly.render_frame_seq, std::memory_order_relaxed);
    image_view *image = &dview->image;
    image->draw_which_buf ^= 1;
    auto *outbuf = static_cast<u32 *>(image->img_buf[image->draw_which_buf].ptr);
    auto &render_debug = th->holly.render_dbg;

#if DC_DIAG
    if (dview->options.size() > RD_DUMP_TA && dview->options[RD_DUMP_TA].button.value) {
        th->holly.request_ta_dump(th->dump_path ? th->dump_path(".txt") : "dc_tadump.txt");
        dview->options[RD_DUMP_TA].button.value = 0;
    }
#endif

    render_debug_pass_buttons(th, dview, render_debug);

    render_debug_history_buttons(th, dview, render_debug);

    static std::vector<u32> sw_scratch(640 * 480);
    static u64 last_seq = ~1ull, last_gen = ~1ull;
    if (th->holly.hw_snap.seq != last_seq || th->holly.inspect_gen != last_gen) {
        th->holly.render_inspect(sw_scratch.data());
        last_seq = th->holly.hw_snap.seq;
        last_gen = th->holly.inspect_gen;
    }
    auto &cap = render_debug.buf[render_debug.rbuf];

    u32 bg_mode = dview->options[RD_DISPLAY].radiogroup.value;
    bool sw_on = bg_mode == 0;
    bool depth_on = bg_mode == 1;
    bool wf_on = dview->options[RD_WIREFRAME].checkbox.value != 0;
    u32 pick = dview->options[RD_PICK].radiogroup.value;
    bool show_list[6];
    for (i32 li = 0; li < 6; li++)
        show_list[li] = dview->options.size() > static_cast<size_t>(RD_LIST_START + li) ? (dview->options[RD_LIST_START + li].checkbox.value != 0) : true;

    bool zoom = dview->options.size() > RD_ZOOM && dview->options[RD_ZOOM].checkbox.value != 0;
    const i32 scale = zoom ? 4 : 1;
    i32 mouse_x = image->mouse_x, mouse_y = image->mouse_y;
    bool over = (mouse_x >= 0 && mouse_x < 640 && mouse_y >= 0 && mouse_y < 480);
    i32 view_x = 0, view_y = 0;
    if (zoom) {
        i32 view_w = 640 / scale, view_h = 480 / scale, center_x = over ? mouse_x : 320, center_y = over ? mouse_y : 240;
        view_x = center_x * (scale - 1) / scale;
        view_x = view_x < 0 ? 0 : (view_x > 640 - view_w ? 640 - view_w : view_x);
        view_y = center_y * (scale - 1) / scale;
        view_y = view_y < 0 ? 0 : (view_y > 480 - view_h ? 480 - view_h : view_y);
    }
    auto draw_wire = [&](f32 ax, f32 ay, f32 bx, f32 by, u32 color) {
        wf_draw_line(outbuf, out_width, 480, static_cast<i32>(lroundf((ax - view_x) * scale)), static_cast<i32>(lroundf((ay - view_y) * scale)),
                     static_cast<i32>(lroundf((bx - view_x) * scale)), static_cast<i32>(lroundf((by - view_y) * scale)), color);
    };

    if (depth_on) {
        f32 max_depth = 1e-9f;
        for (i32 i = 0; i < 640 * 480; i++) if (th->holly.depth_buf[i] > max_depth) max_depth = th->holly.depth_buf[i];
        f32 depth_scale = 255.0f / max_depth;
        for (i32 oy = 0; oy < 480; oy++) for (i32 ox = 0; ox < 640; ox++) {
            i32 src_x = view_x + ox / scale, src_y = view_y + oy / scale;
            i32 gray = static_cast<i32>(th->holly.depth_buf[src_y * 640 + src_x] * depth_scale);
            gray = gray < 0 ? 0 : gray > 255 ? 255 : gray;
            outbuf[oy * out_width + ox] = 0xFF000000u | (static_cast<u32>(gray) << 16) | (static_cast<u32>(gray) << 8) | static_cast<u32>(gray);
        }
    } else if (sw_on) {
        for (i32 oy = 0; oy < 480; oy++)
            for (i32 ox = 0; ox < 640; ox++)
                outbuf[oy * out_width + ox] = sw_scratch[(view_y + oy / scale) * 640 + (view_x + ox / scale)];
    } else {
        for (u32 i = 0, n = out_width * image->height; i < n; i++) outbuf[i] = 0xFF000000u;
    }

    if (wf_on) {
        u32 wire_color = sw_on ? 0xFF606060u : 0xFF20FF20u;
        for (size_t k = 0; k < cap.snap.size(); k++) {
            if (k < cap.snap_list.size() && cap.snap_list[k] < 6 && !show_list[cap.snap_list[k]]) continue;
            auto &poly = cap.snap[k];
            for (u32 i = 0; i < poly.num_vtx; i++) {
                auto &a = poly.vtx[i];
                auto &b = poly.vtx[(i + 1) % poly.num_vtx];
                draw_wire(a.x, a.y, b.x, b.y, wire_color);
            }
        }
    }

    render_debug.hover_x = mouse_x;
    render_debug.hover_y = mouse_y;
    if (over) {
        i32 cursor_x = (mouse_x - view_x) * scale, cursor_y = (mouse_y - view_y) * scale;
        for (i32 dy = 0; dy < scale; dy++) for (i32 dx = 0; dx < scale; dx++) {
            i32 pixel_x = cursor_x + dx, pixel_y = cursor_y + dy;
            if (pixel_x >= 0 && pixel_x < 640 && pixel_y >= 0 && pixel_y < 480) outbuf[pixel_y * out_width + pixel_x] ^= 0x00FFFFFF;
        }
    }

    HOLLY::POLY *hover = nullptr;
    u8 hover_list = 0;
    i32 hover_idx = -1;
    if (over) {
        if (pick == 0) {
            i32 idx = (cap.pixel.size() == 640u * 480u) ? cap.pixel[mouse_y * 640 + mouse_x] : -1;
            if (idx >= 0 && idx < static_cast<i32>(cap.snap.size()) && (cap.snap_list[idx] >= 6 || show_list[cap.snap_list[idx]])) {
                hover = &cap.snap[idx];
                hover_list = cap.snap_list[idx];
                hover_idx = idx;
            }
        } else {
            f32 best = 1e30f;
            for (size_t k = 0; k < cap.snap.size(); k++) {
                if (k < cap.snap_list.size() && cap.snap_list[k] < 6 && !show_list[cap.snap_list[k]]) continue;
                auto &poly = cap.snap[k];
                for (u32 i = 0; i < poly.num_vtx; i++) {
                    auto &a = poly.vtx[i];
                    auto &b = poly.vtx[(i + 1) % poly.num_vtx];
                    f32 dist2 = wf_dist2_pt_seg(static_cast<f32>(mouse_x), static_cast<f32>(mouse_y), a.x, a.y, b.x, b.y);
                    if (dist2 < best) {
                        best = dist2;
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
            draw_wire(a.x, a.y, b.x, b.y, 0xFFFFFF00);
        }
    auto hold_shown = [&] {
        std::lock_guard<std::mutex> lock(th->holly.render_passes_mtx);
        auto &history = th->holly.inspect_history;
        if (th->holly.inspect_hold || history.empty()) return;
        th->holly.inspect_hold = true;
        const u64 newest = history.back().id, shown = th->holly.inspect_shown_id;
        if (shown >= history.front().id && shown <= newest) th->holly.inspect_history_offset = static_cast<u32>(newest - shown);
    };
    if (over && image->mouse_clicked && hover) {
        render_debug.sel_poly = *hover;
        render_debug.sel_list = hover_list;
        render_debug.has_sel = true;
        render_debug.sel_snap = hover_idx;
        hold_shown();
    }

    {
        static i32 stack_mouse_x = -2, stack_mouse_y = -2, depth_idx = 0;
        if (mouse_x != stack_mouse_x || mouse_y != stack_mouse_y) {
            stack_mouse_x = mouse_x;
            stack_mouse_y = mouse_y;
            depth_idx = 0;
        }
        if (over && image->mouse_wheel != 0.0f) {
            auto in_triangle = [](i32 px, i32 py, const HOLLY::VERTEX &a, const HOLLY::VERTEX &b, const HOLLY::VERTEX &c) {
                f32 d1 = (px - b.x) * (a.y - b.y) - (a.x - b.x) * (py - b.y);
                f32 d2 = (px - c.x) * (b.y - c.y) - (b.x - c.x) * (py - c.y);
                f32 d3 = (px - a.x) * (c.y - a.y) - (c.x - a.x) * (py - a.y);
                bool neg = d1 < 0 || d2 < 0 || d3 < 0, pos = d1 > 0 || d2 > 0 || d3 > 0;
                return !(neg && pos);
            };
            std::vector<i32> stack;
            for (size_t k = 0; k < cap.snap.size(); k++) {
                if (k < cap.snap_list.size() && cap.snap_list[k] < 6 && !show_list[cap.snap_list[k]]) continue;
                auto &poly = cap.snap[k];
                if (poly.num_vtx >= 3 && in_triangle(mouse_x, mouse_y, poly.vtx[0], poly.vtx[1], poly.vtx[2])) stack.push_back(static_cast<i32>(k));
            }
            std::reverse(stack.begin(), stack.end());
            if (!stack.empty()) {
                depth_idx += (image->mouse_wheel < 0.0f) ? 1 : -1;
                depth_idx = depth_idx < 0 ? 0 : depth_idx >= static_cast<i32>(stack.size()) ? static_cast<i32>(stack.size()) - 1 : depth_idx;
                render_debug.sel_snap = stack[depth_idx];
                hold_shown();
            }
        }
    }

    render_debug_info_text(th, dview, render_debug, cap, mouse_x, mouse_y);

    if (render_debug.sel_snap >= 0 && render_debug.sel_snap < static_cast<i32>(cap.snap.size())) {
        auto &poly = cap.snap[render_debug.sel_snap];
        for (u32 i = 0; i < poly.num_vtx; i++) {
            auto &a = poly.vtx[i];
            auto &b = poly.vtx[(i + 1) % poly.num_vtx];
            draw_wire(a.x, a.y, b.x, b.y, 0xFF00FFFF);
        }
    }
}

static void setup_image_view_render_debug(core *th, debugger_interface *dbgr) {
    th->dbg.image_views.render_debug = dbgr->make_view(dview_image);
    debugger_view *dview = &th->dbg.image_views.render_debug.get();
    dview->cost = DVCOST_HEAVY_PER_VIEW;
    image_view *image = &dview->image;

    image->width = 640;
    image->height = 480;
    image->viewport.exists = true;
    image->viewport.enabled = true;
    image->viewport.p[0] = (ivec2){0, 0};
    image->viewport.p[1] = (ivec2){640, 480};

    image->update_func.ptr = th;
    image->update_func.func = &render_image_view_render_debug;

    snprintf(image->label, sizeof(image->label), "Render Inspector");

    debugger_widgets_add_textbox(dview->options, "info", 0);
    dview->options.back().post = true;
    auto &pick_group = debugger_widgets_add_radiogroup(dview->options, "Pick by", 1, 0, 0).radiogroup;
    pick_group.add_button("Pixel", 0, 1);
    pick_group.add_button("Polygon", 1, 1);
    auto &display_group = debugger_widgets_add_radiogroup(dview->options, "Display", 1, 0, 0).radiogroup;
    display_group.add_button("Front buffer", 0, 1);
    display_group.add_button("Depth buffer", 1, 1);
    display_group.add_button("None", 2, 1);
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

    console_view *console = &dview->console;

    snprintf(console->name, sizeof(console->name), "System Console");

    th->cpu.dbg.console = console;
}


static void setup_dbglog(debugger_interface *dbgr, core *th) {
    cvec_ptr view_ptr = dbgr->make_view(dview_dbglog);
    debugger_view *dview = &view_ptr.get();
    dbglog_view &event_log = dview->dbglog;
    th->dbg.dvptr = &event_log;
    snprintf(event_log.name, sizeof(event_log.name), "Sega Dreamcast Event Log");
    event_log.has_extra = true;

    dbglog_category_node &root = event_log.get_category_root();
    root.children.reserve(10);
    dbglog_category_node &sh4 = root.add_node(event_log, "SH4", nullptr, 0, 0x80FF80);
    sh4.children.reserve(10);
    sh4.add_node(event_log, "Instructions", "SH4", DCD_SH4_INSTRUCTION, 0x80FF80);
    th->cpu.dbg.dvptr = &event_log;
    th->cpu.dbg.dv_id = DCD_SH4_INSTRUCTION;
    th->cpu.trace.exception_id = DCD_SH4_EXCEPTION;
    th->cpu.trace.ins_id = DCD_SH4_INSTRUCTION;
    th->cpu.trace.irq_id = DCD_SH4_IRQ;
    th->cpu.trace.regread_id = DCD_SH4_REGREAD;
    th->cpu.trace.regwrite_id = DCD_SH4_REGWRITE;
    sh4.add_node(event_log, "Exceptions", "Except", DCD_SH4_EXCEPTION, 0xFFFFFF);
    sh4.add_node(event_log, "IRQs", "IRQ", DCD_SH4_IRQ, 0xFFFFFF);
    sh4.add_node(event_log, "Register Reads", "RegRead", DCD_SH4_REGREAD, 0xFFFFFF);
    sh4.add_node(event_log, "Register Writes", "RegWrite", DCD_SH4_REGWRITE, 0xFFFFFF);

    u32 color = 0x5020FF;
    dbglog_category_node &bus = root.add_node(event_log, "Bus", nullptr, 0, color);
    bus.children.reserve(10);
    bus.add_node(event_log, "Current Issue", "Issue", DCD_GENERAL, color);
    bus.add_node(event_log, "Console Output", "ConsleOut", DCD_BUS_CONSOLE, color);
    bus.add_node(event_log, "Bus Reads", "BusRd", DCD_BUS_READ, color);
    bus.add_node(event_log, "Bus Writes", "BusWr", DCD_BUS_WRITE, color);

    color = 0x5020FF;
    dbglog_category_node &g2 = root.add_node(event_log, "G2", nullptr, 0, color);
    g2.children.reserve(10);
    g2.add_node(event_log, "DMA Start", "DMAstart", DCD_G2_DMA_START, color);
    g2.add_node(event_log, "DMA End", "DMAend", DCD_G2_DMA_END, color);
    g2.add_node(event_log, "DMA Suspend", "DMAsus", DCD_G2_DMA_SUSPEND, color);
    color = 0x5020FF;

    dbglog_category_node &aica = root.add_node(event_log, "AICA", nullptr, 0, color);
    aica.children.reserve(10);
    aica.add_node(event_log, "ARM7DI Instruction", "arm.ins", DCD_AICA_ARM_INSTRUCTION, color);
    aica.add_node(event_log, "ARM7DI Reset", "arm.rst", DCD_AICA_ARM_RESET, color);
    aica.add_node(event_log, "ARM7DI Exception", "arm.exc", DCD_AICA_ARM_EXCEPTION, color);
    th->aica.dbg.dvptr = &event_log;
    th->aica.dbg.dv_id = 0;
    th->aica.cpu.dbg.dvptr = &event_log;
    th->aica.cpu.dbg.dv_id = DCD_AICA_ARM_INSTRUCTION;
    th->aica.cpu.trace.exception_id = DCD_AICA_ARM_EXCEPTION;
    th->aica.trace.cpu_reset_id = DCD_AICA_ARM_RESET;

    dbglog_category_node &gdrom = root.add_node(event_log, "GDROM", nullptr, 0, color);
    gdrom.children.reserve(15);
    gdrom.add_node(event_log, "General", "gdrom.gen", DCD_GDROM_GENERAL, color);
    gdrom.add_node(event_log, "CMD", "gdrom.cmd", DCD_GDROM_CMD_WRITE, color);
    gdrom.add_node(event_log, "ATA CMD", "gdrom.ata", DCD_GDROM_ATA_CMD, color);
    gdrom.add_node(event_log, "SPI CMD", "gdrom.spi", DCD_GDROM_SPI_PACKET, color);
    gdrom.add_node(event_log, "State Change", "gdrom.state", DCD_GDROM_STATE_CHANGE, color);
}

static void readcpumembus(void *ptr, u32 addr, void *dest)
{
    auto *th = static_cast<core *>(ptr);
    u32 offset = 0;
    for (u32 i = 0; i < 4; i++) {
        u32 word = static_cast<u32>(th->debugger_read<4>((addr + offset) & 0x1FFF'FFFF));
        cW32(dest, offset, word);
        offset += 4;
    }
}


static void setup_memory_view(core *th, debugger_interface *dbgr) {
    th->dbg.memory = dbgr->make_view(dview_memory);
    debugger_view *dview = &th->dbg.memory.get();
    memory_view *memory = &dview->memory;
    memory->add_module("CPU Bus", 0, 8, 0, 0x1EFFFFFF, th, &readcpumembus);
}

static void create_and_bind_registers_sh4(core *th, disassembly_view *dv)
{
    u32 idx = 0;
    for (u32 i = 0; i < 16; i++) {
        cpu_reg_context *reg = &dv->cpu.regs.emplace_back();
        snprintf(reg->name, sizeof(reg->name), "R%d", i);
        reg->kind = RK_int32;
        reg->index = idx++;
    }
    static const char *sysnames[] = {"PC", "PR", "GBR", "VBR", "MACH", "MACL", "SR", "FPUL", "FPSCR", "SSR", "SPC"};
    for (auto nm : sysnames) {
        cpu_reg_context *reg = &dv->cpu.regs.emplace_back();
        snprintf(reg->name, sizeof(reg->name), "%s", nm);
        reg->kind = RK_int32;
        reg->index = idx++;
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
    auto &regs = th->cpu.regs;
    for (u32 i = 0; i < 16; i++) th->dbg.dasm_sh4.R[i]->int32_data = regs.R[i];
    th->dbg.dasm_sh4.PC->int32_data = regs.PC;
    th->dbg.dasm_sh4.PR->int32_data = regs.PR;
    th->dbg.dasm_sh4.GBR->int32_data = regs.GBR;
    th->dbg.dasm_sh4.VBR->int32_data = regs.VBR;
    th->dbg.dasm_sh4.SR->int32_data = regs.SR.u;
    th->dbg.dasm_sh4.SSR->int32_data = regs.SSR;
    th->dbg.dasm_sh4.SPC->int32_data = regs.SPC;
    th->dbg.dasm_sh4.MACH->int32_data = regs.MACH;
    th->dbg.dasm_sh4.MACL->int32_data = regs.MACL;
    th->dbg.dasm_sh4.FPUL->int32_data = regs.FPUL.u;
    th->dbg.dasm_sh4.FPSCR->int32_data = regs.FPSCR.u;
}

static disassembly_vars get_disassembly_vars_sh4(void *ptr, disassembly_view &dv)
{
    auto *th = static_cast<core *>(ptr);
    disassembly_vars vars;
    vars.address_of_executing_instruction = th->cpu.regs.PC;
    vars.current_clock_cycle = th->master_cycles;
    return vars;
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
    cvec_ptr<debugger_view> view_ptr = dbgr->make_view(dview_disassembly);
    debugger_view *dview = &view_ptr.get();
    disassembly_view *dasm = &dview->disassembly;
    dasm->mem_end = 0xFFFFFFFF;
    dasm->addr_column_size = 8;
    dasm->has_context = 0;
    dasm->processor_name.sprintf("sh4");
    dasm->gdb_arch = "sh4";
    dasm->gdb_feature = "org.gnu.gdb.sh.core";

    create_and_bind_registers_sh4(th, dasm);
    dasm->breakpoints.bind(&th->cpu.breakpoints);
    dasm->print_addr.ptr = static_cast<void *>(th);
    dasm->print_addr.func = &print_addr_sh4;
    dasm->fill_view.ptr = static_cast<void *>(th);
    dasm->fill_view.func = &fill_disassembly_view_sh4;
    dasm->get_disassembly.ptr = static_cast<void *>(th);
    dasm->get_disassembly.func = &get_disassembly_sh4;
    dasm->get_disassembly_vars.ptr = static_cast<void *>(th);
    dasm->get_disassembly_vars.func = &get_disassembly_vars_sh4;
}

static const char *DC_LIST_NAMES[6] = {"Opaque", "OpMV", "Translu", "TrMV", "PunchThr", "Sprite"};

static void populate_command_list_dc(debugger_interface *, debugger_view *dview, void *ptr, u32)
{
    auto *th = static_cast<core *>(ptr);
    auto &render_debug = th->holly.render_dbg;
    auto &cap = render_debug.buf[render_debug.rbuf];
    command_list_view &command_list = dview->command_list;

    u32 count = static_cast<u32>(cap.snap.size());
    command_list.category_names = DC_LIST_NAMES;
    command_list.num_categories = 6;
    command_list.entries.resize(count);
    command_list.disabled.resize(count);

    if (command_list.generation != render_debug.cl_gen) {
        for (u32 k = 0; k < count; k++) {
            u8 list_type = k < cap.snap_list.size() ? cap.snap_list[k] : 0;
            if (list_type >= 6) list_type = 0;
            u32 snap_index = k < cap.snap_idx.size() ? cap.snap_idx[k] : 0;
            auto &disabled = th->holly.inspect_disabled[list_type];
            if (disabled.size() <= snap_index) disabled.resize(snap_index + 1, 0);
            disabled[snap_index] = command_list.disabled[k];
        }
        th->holly.inspect_gen++;
        render_debug.cl_gen = command_list.generation;
    } else {
        for (u32 k = 0; k < count; k++) {
            u8 list_type = k < cap.snap_list.size() ? cap.snap_list[k] : 0;
            if (list_type >= 6) list_type = 0;
            u32 snap_index = k < cap.snap_idx.size() ? cap.snap_idx[k] : 0;
            auto &disabled = th->holly.inspect_disabled[list_type];
            command_list.disabled[k] = (snap_index < disabled.size() && disabled[snap_index]) ? 1 : 0;
        }
    }

    if (command_list.sel_index != render_debug.cl_sel) render_debug.sel_snap = command_list.sel_index;
    else if (render_debug.sel_snap != command_list.sel_index) command_list.sel_index = render_debug.sel_snap;
    render_debug.cl_sel = command_list.sel_index;

    for (u32 k = 0; k < count; k++) {
        u8 list_type = k < cap.snap_list.size() ? cap.snap_list[k] : 0;
        auto &poly = cap.snap[k];
        command_list_entry &entry = command_list.entries[k];
        entry.index = k;
        entry.category = list_type < 6 ? list_type : 0;
        if (list_type == 1 || list_type == 3) {
            u32 instr = poly.isp_tsp_word.depth_compare_mode & 7;
            snprintf(entry.text, sizeof entry.text, "mv %s%u pcw.vol%u pcw.shad%u cull%u v%u",
                rd_mv_instr_names[instr], instr, poly.pcw.volume, poly.pcw.shadow,
                poly.isp_tsp_word.culling_mode, poly.num_vtx);
        } else if (poly.pcw.texture)
            snprintf(entry.text, sizeof entry.text, "tex fmt%u %ux%u blend%u/%u depth%u v%u",
                poly.tcw.normal.pixel_format, 8u << poly.tsp_word.tex_u_size, 8u << poly.tsp_word.tex_v_size,
                poly.tsp_word.SRC_alpha_instr, poly.tsp_word.DST_alpha_instr, poly.isp_tsp_word.depth_compare_mode, poly.num_vtx);
        else
            snprintf(entry.text, sizeof entry.text, "untex blend%u/%u depth%u v%u",
                poly.tsp_word.SRC_alpha_instr, poly.tsp_word.DST_alpha_instr, poly.isp_tsp_word.depth_compare_mode, poly.num_vtx);
    }
}

static void setup_command_list_dc(core *th, debugger_interface *dbgr)
{
    th->dbg.cmd_list = dbgr->make_view(dview_command_list);
    command_list_view &command_list = th->dbg.cmd_list.get().command_list;
    snprintf(command_list.label, sizeof(command_list.label), "Polygon Inspector");
    command_list.update_func.ptr = th;
    command_list.update_func.func = &populate_command_list_dc;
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
