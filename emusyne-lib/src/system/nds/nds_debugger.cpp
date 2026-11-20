#include <cstring>
#include <cassert>
#include <cstdlib>
#include <cmath>

#include "helpers/color.h"
#include "nds.h"
#include "nds_bus.h"
#include "nds_debugger.h"

namespace NDS {
#define PAL_BOX_SIZE 10
#define PAL_BOX_SIZE_W_BORDER 11

static void render_image_view_palette(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;
    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    memset(outbuf, 0, static_cast<size_t>(out_width) * iv->height * sizeof(u32));
    u32 which = dview->options[0].radiogroup.value;

    // We get a 32x32 playground, ish.
    // That's 1000 colors, but extended palettes have 4000.

    if (which == 0) {

        for (u32 eng_num = 0; eng_num < 2; eng_num++) {
            auto &eng = th->ppu.eng2d[eng_num];
            u32 upper_row = 0;
            u32 offset = 0;
            u32 y_offset = 0;
            u32 x_offset = eng_num * ((16 * PAL_BOX_SIZE_W_BORDER) + 1);
            // iv->width = ((16 * PAL_BOX_SIZE_W_BORDER * 2) + 2);

            for (u32 lohi = 0; lohi < 0x200; lohi += 0x100) { // lohi = bg or OBJ palettes
                u16 *curpal = lohi == 0 ? reinterpret_cast<u16 *>(eng.mem.bg_palette) : reinterpret_cast<u16 *>(eng.mem.obj_palette);
                for (u32 palette = 0; palette < 16; palette++) {
                    for (u32 color = 0; color < 16; color++) {
                        u32 y_top = y_offset + offset + upper_row;
                        u32 x_left = x_offset + (color * PAL_BOX_SIZE_W_BORDER);
                        u32 c = gba_to_screen(curpal[(palette << 4) + color]);
                        for (u32 y = 0; y < PAL_BOX_SIZE; y++) {
                            u32 *box_ptr = (outbuf + ((y_top + y) * out_width) + x_left);
                            for (u32 x = 0; x < PAL_BOX_SIZE; x++) {
                                box_ptr[x] = c;
                            }
                        }
                    }
                    y_offset += PAL_BOX_SIZE;
                }
                offset += 2;
            }
        }
    }
    else {
        u32 eng_num;
        u32 slot_num;
        /*u8 *ptr;
        switch(which) {
            case 0:

        }*/
    }
}

#define PAL_BOX_SIZE 10
#define PAL_BOX_SIZE_W_BORDER 11

static void setup_image_view_palettes(core *th, debugger_interface *dbgr)
{
    debugger_view *dview;
    th->dbg.image_views.palettes = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.palettes.get();
    image_view *iv = &dview->image;

    iv->width = (64 * PAL_BOX_SIZE_W_BORDER) + 10;
    iv->height = (64 * PAL_BOX_SIZE_W_BORDER) + 10;

    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = ivec2( 0, 0 );
    iv->viewport.p[1] = ivec2( iv->width, iv->height );

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_palette;
    snprintf(iv->label, sizeof(iv->label), "Palettes Viewer");

    debugger_widget &rg = debugger_widgets_add_radiogroup(dview->options, "Which", 1, 0, 0);
    rg.radiogroup.add_button("Regular", 0, 1);
    rg.radiogroup.add_button("EngA Ext.BG", 1, 1);
    rg.radiogroup.add_button("EngA Ext.OBJ", 2, 1);
    rg.radiogroup.add_button("EngB Ext.BG", 3, 1);
    rg.radiogroup.add_button("EngB Ext.OBJ", 4, 1);
}

static void draw_line(u32 *outbuf, i32 out_width, i32 out_height, i32 x0, i32 y0, i32 x1, i32 y1)
{
    i32 dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    i32 dy = -abs (y1 - y0), sy = y0 < y1 ? 1 : -1;
    i32 err = dx + dy, e2; /* error value e_xy */

    for (;;) {
        if ((x0 >= 0) && (y0 >= 0) && (x0 < out_width) && (y0 < out_height)) outbuf[(out_width * y0) + x0] = 0xFFFFFFFF;
        if (x0 == x1 && y0 == y1) break;
        e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; } /* e_xy+e_x > 0 */
        if (e2 <= dx) { err += dx; y0 += sy; } /* e_xy+e_y < 0 */
    }
}

#define NDS_COL_WIRE 0xFF8C8C8Cu
#define NDS_COL_WIRE_DIS 0xFF303060u
#define NDS_COL_HOVER 0xFF00FFFFu
#define NDS_COL_SELECT 0xFFFFFF00u

static void draw_line_c(u32 *outbuf, i32 out_width, i32 out_height, i32 x0, i32 y0, i32 x1, i32 y1, u32 color)
{
    i32 dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    i32 dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    i32 err = dx + dy, e2;
    for (;;) {
        if ((x0 >= 0) && (y0 >= 0) && (x0 < out_width) && (y0 < out_height)) outbuf[(out_width * y0) + x0] = color;
        if (x0 == x1 && y0 == y1) break;
        e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static i64 nds_dist2_pt_seg(i64 px, i64 py, i64 ax, i64 ay, i64 bx, i64 by)
{
    i64 dx = bx - ax, dy = by - ay;
    if (dx == 0 && dy == 0) { i64 ex = px - ax, ey = py - ay; return ex * ex + ey * ey; }
    f64 t = static_cast<f64>((px - ax) * dx + (py - ay) * dy) / static_cast<f64>(dx * dx + dy * dy);
    if (t < 0) t = 0; else if (t > 1) t = 1;
    f64 cx = static_cast<f64>(ax) + t * static_cast<f64>(dx), cy = static_cast<f64>(ay) + t * static_cast<f64>(dy);
    f64 ex = static_cast<f64>(px) - cx, ey = static_cast<f64>(py) - cy;
    return static_cast<i64>(ex * ex + ey * ey);
}

static i32 nds_inspect_edge_pick(GFX::BUFFERS *buf, i32 mx, i32 my)
{
    i32 best = -1;
    i64 bestd = 36;
    for (u32 i = 0; i < buf->polygon_index; i++) {
        auto *p = &buf->polygon[i];
        if (p->attr.mode == 3) continue;
        auto *v1 = p->vertex_list.first;
        if (!v1) continue;
        for (i32 vn = 0; vn < p->vertex_list.len; vn++) {
            auto *v0 = v1; v1 = v1->next; if (!v1) v1 = p->vertex_list.first;
            i64 d = nds_dist2_pt_seg(mx, my, v0->data.xyzw[0], v0->data.xyzw[1], v1->data.xyzw[0], v1->data.xyzw[1]);
            if (d < bestd) { bestd = d; best = static_cast<i32>(i); }
        }
    }
    return best;
}

static void nds_inspect_draw_poly_wire(u32 *outbuf, i32 out_width, GFX::POLY *p, u32 color)
{
    auto *v1 = p->vertex_list.first;
    if (!v1) return;
    for (i32 vn = 0; vn < p->vertex_list.len; vn++) {
        auto *v0 = v1; v1 = v1->next; if (!v1) v1 = p->vertex_list.first;
        draw_line_c(outbuf, out_width, 192, v0->data.xyzw[0], v0->data.xyzw[1], v1->data.xyzw[0], v1->data.xyzw[1], color);
    }
}

static void nds_inspect_fill_info(GFX::BUFFERS *buf, i32 bidx, debugger_widget_textbox *tb)
{
    tb->clear();
    if (bidx < 0 || static_cast<u32>(bidx) >= buf->polygon_index) { tb->sprintf("click a polygon to inspect"); return; }
    auto *p = &buf->polygon[bidx];
    static const char *modes[4] = {"modulation", "decal", "toon/hi", "shadow"};
    static const char *fmts[8] = {"none", "A3I5", "2bpp", "4bpp", "8bpp", "cmp4x4", "A5I3", "direct"};
    static const char *vmodes[4] = {"tri", "quad", "tri-strip", "quad-strip"};
    tb->sprintf("poly #%d  (%s)\n", bidx, p->is_translucent ? "translucent" : "opaque");
    tb->sprintf("mode:%s  alpha:%d  poly_id:%d\n", modes[p->attr.mode], p->attr.alpha, p->attr.poly_id);
    tb->sprintf("verts:%d (%s)  front:%d back:%d\n", p->vertex_list.len, vmodes[p->vertex_mode & 3], p->attr.render_front, p->attr.render_back);
    tb->sprintf("depth:%s  fog:%d  lights:%d%d%d%d\n", p->attr.depth_test_mode ? "==" : "<", p->attr.fog_enable,
                p->attr.light0_enable, p->attr.light1_enable, p->attr.light2_enable, p->attr.light3_enable);
    if (p->tex_param.format) {
        tb->sprintf("tex:%s %dx%d  rep:%d%d flip:%d%d\n", fmts[p->tex_param.format], 8 << p->tex_param.sz_s, 8 << p->tex_param.sz_t,
                    p->tex_param.repeat_s, p->tex_param.repeat_t, p->tex_param.flip_s, p->tex_param.flip_t);
        tb->sprintf("tex_addr:%05x  pltt:%05x\n", p->tex_param.vram_offset << 3, p->pltt_base);
    } else {
        tb->sprintf("tex: none\n");
    }
    auto *v = p->vertex_list.first;
    for (i32 i = 0; i < p->vertex_list.len && i < 8 && v; i++, v = v->next) {
        tb->sprintf(" v%d xy(%d,%d) z%d uv(%.1f,%.1f)\n", i, v->data.xyzw[0], v->data.xyzw[1], v->data.xyzw[2],
                    v->data.uv[0] / 16.0f, v->data.uv[1] / 16.0f);
    }
}

static void nds_inspect_render_common(core *th, image_view *iv, GFX::BUFFERS *buf, GFX::LINEBUFFER *lb,
                                      u32 out_width, i32 display_mode, i32 pick_mode, bool wireframe,
                                      debugger_widget_textbox *info_tb)
{
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    for (u32 i = 0; i < out_width * 192; i++) outbuf[i] = 0xFF000000u;

    if (display_mode == 0) {
        for (u32 y = 0; y < 192; y++) {
            u32 *out_line = outbuf + (y * out_width);
            for (u32 x = 0; x < 256; x++) out_line[x] = nds_to_screen(lb[y].rgb[x]);
        }
    } else if (display_mode == 1) {
        for (u32 y = 0; y < 192; y++) {
            u32 *out_line = outbuf + (y * out_width);
            for (u32 x = 0; x < 256; x++) {
                u32 g = (lb[y].depth[x] >> 16) & 0xFF;
                out_line[x] = 0xFF000000u | (g << 16) | (g << 8) | g;
            }
        }
    } else {
        u32 *screen = (th->ppu.io.display_swap ^ 1) ? th->ppu.cur_output_bot : th->ppu.cur_output_top;
        if (screen)
            for (u32 y = 0; y < 192; y++) {
                u32 *out_line = outbuf + (y * out_width);
                for (u32 x = 0; x < 256; x++) out_line[x] = screen[y * 256 + x];
            }
    }

    i32 mx = iv->mouse_x, my = iv->mouse_y;
    i32 hover = -1;
    if (iv->mouse_over && mx >= 0 && mx < 256 && my >= 0 && my < 192) {
        if (pick_mode == 0) { u16 dp = lb[my].dbg_poly[mx]; hover = dp ? static_cast<i32>(dp) - 1 : -1; }
        else hover = nds_inspect_edge_pick(buf, mx, my);
    }
    th->ge.inspect.hover_poly = hover;
    if (iv->mouse_clicked && hover >= 0) {
        th->ge.inspect.sel_poly = (th->ge.inspect.sel_poly == hover) ? -1 : hover;
    }
    i32 sel = th->ge.inspect.sel_poly;

    if (wireframe) {
        for (u32 i = 0; i < buf->polygon_index; i++) {
            if (static_cast<i32>(i) == sel || static_cast<i32>(i) == hover) continue;
            auto *p = &buf->polygon[i];
            if (p->attr.mode == 3) continue;
            bool dis = (i < NDS_INSPECT_MAX_POLY && th->ge.inspect.disabled[i]);
            nds_inspect_draw_poly_wire(outbuf, out_width, p, dis ? NDS_COL_WIRE_DIS : NDS_COL_WIRE);
        }
    }
    if (hover >= 0 && hover != sel && static_cast<u32>(hover) < buf->polygon_index)
        nds_inspect_draw_poly_wire(outbuf, out_width, &buf->polygon[hover], NDS_COL_HOVER);
    if (sel >= 0 && static_cast<u32>(sel) < buf->polygon_index)
        nds_inspect_draw_poly_wire(outbuf, out_width, &buf->polygon[sel], NDS_COL_SELECT);

    if (info_tb) nds_inspect_fill_info(buf, sel, info_tb);
}

static void render_image_view_render_inspect(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width)
{
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;
    i32 display_mode = dview->options[0].radiogroup.value;
    i32 pick_mode = dview->options[1].radiogroup.value;
    bool wireframe = dview->options[2].checkbox.value;
    auto *info_tb = &dview->options[3].textbox;
    auto *buf = &th->ge.buffers[th->ge.ge_has_buffer ^ 1];
    th->re.render_debug_now(buf, th->re.out.inspect_linebuffer, &th->re.inspect_render_list);
    nds_inspect_render_common(th, &dview->image, buf, th->re.out.inspect_linebuffer, out_width, display_mode, pick_mode, wireframe, info_tb);
}

static void render_image_view_tex_inspect(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width)
{
    auto *th = static_cast<core *>(ptr);
    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    for (u32 i = 0; i < out_width * iv->height; i++) outbuf[i] = 0xFF101010u;
    auto *tb = &dview->options[0].textbox;
    tb->clear();

    auto *buf = &th->ge.buffers[th->ge.ge_has_buffer ^ 1];
    i32 sel = th->ge.inspect.sel_poly;
    if (sel < 0 || static_cast<u32>(sel) >= buf->polygon_index) { tb->sprintf("no polygon selected"); return; }
    auto *p = &buf->polygon[sel];
    if (!p->tex_param.format || !p->sampler.filled_out || !p->sampler.sample) {
        tb->sprintf("poly #%d has no texture", sel);
        return;
    }
    u32 w = p->sampler.s_size, h = p->sampler.t_size;
    tb->sprintf("poly #%d  %ux%u  fmt:%d  addr:%05x", sel, w, h, p->tex_param.format, p->sampler.tex_addr);
    u32 dw = w > out_width ? out_width : w;
    u32 dh = h > iv->height ? iv->height : h;
    for (u32 t = 0; t < dh; t++) {
        u32 *out_line = outbuf + (t * out_width);
        for (u32 s = 0; s < dw; s++) {
            u32 r, g, b, a;
            p->sampler.sample(th, &p->sampler, p, s, t, &r, &g, &b, &a);
            if (a == 0) { out_line[s] = 0xFF101010u; continue; }
            out_line[s] = nds_to_screen(r | (g << 6) | (b << 12));
        }
    }
}

static void render_image_view_re_wireframe(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;

    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    memset(outbuf, 0, out_width * 4 * 192);
    auto *b = &th->ge.buffers[th->ge.ge_has_buffer ^ 1];

    debugger_widget_textbox *tb = &dview->options[0].textbox;
    tb->clear();
    tb->sprintf( "#poly:%d", b->polygon_index);

    for (u32 i = 0; i < b->polygon_index; i++) {
        auto *p = &b->polygon[i];
        if (p->attr.mode > 2) continue;
        GFX::VTX_list_node *v0, *v1;
        v1 = p->vertex_list.first;
        for (i32 vn = 1; vn < p->vertex_list.len+1; vn++) {
            v0 = v1;
            v1 = v1->next;
            if (!v1) v1 = p->vertex_list.first;

            GFX::VTX_list_node *n0, *n1;
            if (v0->data.xyzw[1] < v1->data.xyzw[1]) {
                n0 = v0;
                n1 = v1;
            }
            else {
                n0 = v1;
                n1 = v0;
            }
            draw_line(outbuf, out_width, 192, n0->data.xyzw[0], n0->data.xyzw[1], n1->data.xyzw[0], n1->data.xyzw[1]);
        }
    }
}

static inline u32 C18to15(u32 c)
{
    return (((c >> 13) & 0x1F) << 10) | (((c >> 7) & 0x1F) << 5) | ((c >> 1) & 0x1F);
}

#define PI 3.14159265358979323846f
#define TWO_PI (2.0f * PI)
#define MAX_PITCH (PI * 0.495f)

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float wrap_angle(float a)
{
    while (a < 0.0f) a += TWO_PI;
    while (a >= TWO_PI) a -= TWO_PI;
    return a;
}

void core::update_debug_cam_matrix() {
    auto *dview = &dbg.image_views.debug_cam.get();
    image_view *iv = &dview->image;
    auto *c = &iv->FPS_controls;
    float pitch = c->rot[0] * TWO_PI;
    f32 yaw = c->rot[1] * TWO_PI;

    // Clamp pitch, wrap yaw
    pitch = clampf(pitch, -MAX_PITCH, MAX_PITCH);
    yaw = wrap_angle(yaw);

    // Write back normalized values
    c->rot[0] = pitch / TWO_PI;
    c->rot[1] = yaw / TWO_PI;

    float cp = cosf(pitch);
    float sp = sinf(pitch);
    float cy = cosf(yaw);
    float sy = sinf(yaw);

    // Forward vector
    f32 fx = cp * sy;
    f32 fy = sp;
    float fz = -cp * cy;

    // Right vector
    f32 rx = cy;
    f32 ry = 0.0f;
    f32 rz = sy;

    // Up vector (cross(right, forward))
    float ux = -sp * sy;
    f32 uy = cp;
    f32 uz = sp * cy;

    float px = c->pos[0];
    float py = c->pos[1];
    float pz = c->pos[2];

    float m[16];

    // The view matrix in the geometry engine's layout: it multiplies row vectors, so the rotation is transposed
    // and the translation is the bottom row.
    m[0] = rx; m[1] = ux; m[2] = -fx; m[3] = 0.0f;
    m[4] = ry; m[5] = uy; m[6] = -fy; m[7] = 0.0f;
    m[8] = rz; m[9] = uz; m[10] = -fz; m[11] = 0.0f;
    m[12] = -(rx * px + ry * py + rz * pz);
    m[13] = -(ux * px + uy * py + uz * pz);
    m[14] = fx * px + fy * py + fz * pz;
    m[15] = 1.0f;
    for (u32 i = 0; i < 16; i++) {
        const i32 value = static_cast<i32>(lround(m[i] * 4096.0f));
        if (ge.debug_cam.mtx[i] != value) ge.clip_mtx_dirty = true;
        ge.debug_cam.mtx[i] = value;
    }
}


static void render_image_view_debug_cam(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;
    i32 display_mode = dview->options[0].radiogroup.value;
    i32 pick_mode = dview->options[1].radiogroup.value;
    bool wireframe = dview->options[2].checkbox.value;
    auto *info_tb = &dview->options[3].textbox;
    auto *buf = &th->ge.debug_cam.buffers[th->ge.ge_has_buffer ^ 1];
    th->re.render_debug_now(buf, th->re.out.debug_linebuffer, &th->re.debug_render_list);
    nds_inspect_render_common(th, &dview->image, buf, th->re.out.debug_linebuffer, out_width, display_mode, pick_mode, wireframe, info_tb);
}


static void render_image_view_re_output(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;

    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    memset(outbuf, 0, out_width * 4 * 192);
    auto *b = &th->ge.buffers[th->ge.ge_has_buffer ^ 1];

    for (u32 y = 0; y < 192; y++) {
        auto *lbuf = &th->re.out.linebuffer[y];
        u32 *out_line = outbuf + (y * out_width);
        for (u32 x = 0; x < 256; x++) {
            out_line[x] = nds_to_screen(lbuf->rgb[x]);
        }
    }
}

static void set_info_A(char *mapstr, u32 mst, u32 ofs, u32 *mapaddr_start, u32 *mapaddr_end)
{
    switch(mst) {
        case 0:
            snprintf(mapstr, 50, "arm9");
            *mapaddr_start = 0x06800000;
            break;
        case 1:
            snprintf(mapstr, 50, "arm9+engA BG VRAM");
            *mapaddr_start = 0x20000 * ofs;
            break;
        case 2:
            snprintf(mapstr, 50, "arm9+engA OBJ VRAM");
            *mapaddr_start = 0x20000 * (ofs & 1);
            break;
        case 3:
            snprintf(mapstr, 50, "3d texture");
            *mapaddr_start = 0x20000 * ofs;
            break;
        default: NOGOHERE;
    }
    *mapaddr_end = *mapaddr_start + 0x1FFFF;
}

static void set_info_B(char *mapstr, u32 mst, u32 ofs, u32 *mapaddr_start, u32 *mapaddr_end) {
    switch (mst) {
        case 0:
            snprintf(mapstr, 50, "arm9");
            *mapaddr_start = 0x06820000;
            break;
        case 1:
            snprintf(mapstr, 50, "arm9+engA BG VRAM");
            *mapaddr_start = 0x20000 * ofs;
            break;
        case 2:
            snprintf(mapstr, 50, "arm9+engA OBJ VRAM");
            *mapaddr_start = 0x20000 * (ofs & 1);
            break;
        case 3:
            snprintf(mapstr, 50, "3d texture");
            *mapaddr_start = 0x20000 * ofs;
            break;
        default:
            NOGOHERE;
    }
    *mapaddr_end = *mapaddr_start + 0x1FFFF;
}

static void set_info_C(char *mapstr, u32 mst, u32 ofs, u32 *mapaddr_start, u32 *mapaddr_end) {
    switch (mst) {
        case 0:
            snprintf(mapstr, 50, "arm9");
            *mapaddr_start = 0x06840000;
            break;
        case 1:
            snprintf(mapstr, 50, "arm9+engA BG VRAM");
            *mapaddr_start = 0x20000 * ofs;
            break;
        case 2:
            snprintf(mapstr, 50, "arm7");
            *mapaddr_start = 0x06000000 + (0x20000 * (ofs & 1));
            break;
        case 3:
            snprintf(mapstr, 50, "3d texture");
            *mapaddr_start = 0x20000 * ofs;
            break;
        case 4:
            snprintf(mapstr, 50, "arm9+engB BG VRAM");
            *mapaddr_start = 0;
            break;
        default:
            NOGOHERE;
    }
    *mapaddr_end = *mapaddr_start + 0x1FFFF;
}

static void set_info_D(char *mapstr, u32 mst, u32 ofs, u32 *mapaddr_start, u32 *mapaddr_end) {
    switch (mst) {
        case 0:
            snprintf(mapstr, 50, "arm9");
            *mapaddr_start = 0x06860000;
            break;
        case 1:
            snprintf(mapstr, 50, "arm9+engA BG VRAM");
            *mapaddr_start = 0x20000 * ofs;
            break;
        case 2:
            snprintf(mapstr, 50, "arm7");
            *mapaddr_start = 0x06000000 + (0x20000 * (ofs & 1));
            break;
        case 3:
            snprintf(mapstr, 50, "3d texture");
            *mapaddr_start = 0x20000 * ofs;
            break;
        case 4:
            snprintf(mapstr, 50, "arm9+engB OBJ VRAM");
            *mapaddr_start = 0;
            break;
        default:
            NOGOHERE;
    }
    *mapaddr_end = *mapaddr_start + 0x1FFFF;
}

static void set_info_E(char *mapstr, u32 mst, u32 ofs, u32 *mapaddr_start, u32 *mapaddr_end) {
    switch (mst) {
        case 0:
            snprintf(mapstr, 50, "arm9");
            *mapaddr_start = 0x06880000;
            break;
        case 1:
            snprintf(mapstr, 50, "arm9+engA BG VRAM");
            *mapaddr_start = 0;
            break;
        case 2:
            snprintf(mapstr, 50, "arm9+engA OBJ VRAM");
            *mapaddr_start = 0;
            break;
        case 3:
            snprintf(mapstr, 50, "3d palette 0-3");
            *mapaddr_start = 0;
            break;
        case 4:
            snprintf(mapstr, 50, "engA BG extended palette 0-3");
            *mapaddr_start = 0;
            *mapaddr_end = 0x7FFF;
            return;
    }
    *mapaddr_end = *mapaddr_start + 0xFFFF;
}

static void set_info_F(char *mapstr, u32 mst, u32 ofs, u32 *mapaddr_start, u32 *mapaddr_end) {
    switch (mst) {
        case 0:
            snprintf(mapstr, 50, "arm9");
            *mapaddr_start = 0x06890000;
            break;
        case 1:
            snprintf(mapstr, 50, "arm9+engA BG VRAM");
            *mapaddr_start = (0x4000 * (ofs & 1)) + (0x10000 * ((ofs >> 1) & 1));
            break;
        case 2:
            snprintf(mapstr, 50, "arm9+engA OBJ VRAM");
            *mapaddr_start = (0x4000*(ofs & 1)) + (0x10000 * ((ofs >> 1) & 1));
            break;
        case 3:
            snprintf(mapstr, 50, "3d palette %d", (ofs & 1) + ((ofs & 2) << 1));
            *mapaddr_start = 0x4000 * ((ofs & 1) + ((ofs & 2) << 1));
            break;
        case 4: {
            char *ptr = mapstr;
            ptr += snprintf(ptr, 50-(ptr-mapstr), "engA BG extended palette ");
            if ((ofs & 1) == 0) {
                ptr += snprintf(ptr, 50-(ptr-mapstr), "slot 0-1");
                *mapaddr_start = 0;
            }
            else {
                ptr += snprintf(ptr, 50-(ptr-mapstr), "slot 2-3");
                *mapaddr_start = 0x4000;
            }
            break; }
        case 5:
            snprintf(mapstr, 50, "engA OBJ extended palette");
            *mapaddr_start = 0;
            *mapaddr_end = 0x1FFF;
            return;
    }
    *mapaddr_end = *mapaddr_start + 0x3FFF;
}

static void set_info_G(char *mapstr, u32 mst, u32 ofs, u32 *mapaddr_start, u32 *mapaddr_end) {
    switch (mst) {
        case 0:
            snprintf(mapstr, 50, "arm9");
            *mapaddr_start = 0x06894000;
            break;
        case 1:
            snprintf(mapstr, 50, "arm9+engA BG VRAM");
            *mapaddr_start = (0x4000 * (ofs & 1)) + (0x10000 * ((ofs >> 1) & 1));
            break;
        case 2:
            snprintf(mapstr, 50, "arm9+engA OBJ VRAM");
            *mapaddr_start = (0x4000 * (ofs & 1)) + (0x10000 * ((ofs >> 1) & 1));
            break;
        case 3:
            snprintf(mapstr, 50, "3d palette %d", ((ofs & 1) + ((ofs & 2) << 1)));
            *mapaddr_start = 0x4000 * ((ofs & 1) + ((ofs & 2) << 1));
            break;
        case 4: {
            char *ptr = mapstr;
            ptr += snprintf(ptr, 50-(ptr-mapstr), "engA BG extended palette ");
            if ((ofs & 1) == 0) {
                ptr += snprintf(ptr, 50-(ptr-mapstr), "slot 0-1");
                *mapaddr_start = 0;
            }
            else {
                ptr += snprintf(ptr, 50-(ptr-mapstr), "slot 2-3");
                *mapaddr_start = 0x4000;
            }
            break; }
        case 5:
            snprintf(mapstr, 50, "engA OBJ extended palette");
            *mapaddr_start = 0;
            *mapaddr_end = 0x1FFF;
            return;
    }
    *mapaddr_end = *mapaddr_start + 0x3FFF;
}

static void set_info_H(char *mapstr, u32 mst, u32 ofs, u32 *mapaddr_start, u32 *mapaddr_end) {
    switch (mst) {
        case 0:
            snprintf(mapstr, 50, "arm9");
            *mapaddr_start = 0x06898000;
            break;
        case 1:
            snprintf(mapstr, 50, "arm9+engB BG VRAM");
            *mapaddr_start = 0;
            break;
        case 2:
            snprintf(mapstr, 50, "engB BG extended palette 0-3");
            *mapaddr_start = 0;
            break;
    }
    *mapaddr_end = *mapaddr_start + 0x7FFF;
}

static void set_info_I(char *mapstr, u32 mst, u32 ofs, u32 *mapaddr_start, u32 *mapaddr_end) {
    switch (mst) {
        case 0:
            snprintf(mapstr, 50, "arm9");
            *mapaddr_start = 0x068A0000;
            break;
        case 1:
            snprintf(mapstr, 50, "arm9+engB BG VRAM");
            *mapaddr_start = 0x8000;
            break;
        case 2:
            snprintf(mapstr, 50, "arm9+engB OBJ VRAM");
            *mapaddr_start = 0;
            break;
        case 3:
            snprintf(mapstr, 50, "engB OBJ extended palette");
            *mapaddr_start = 0;
            *mapaddr_end = 0x1FFF;
            return;
    }
    *mapaddr_end = *mapaddr_start + 0x3FFF;
}

static void classify_bg_kind(core *th, PPU::ENG2D *eng, u32 bgnum, jsm_string *js)
{
    auto *bg = &eng->BG[bgnum];

#define cl(...) { js->sprintf(__VA_ARGS__); return; }
    if ((eng->num == 0) && (bgnum == 0) && (bg->do3d)) cl("3d")
    if (bgnum < 2) {
        cl("text");
        return;
    }
    if (bgnum == 2) {
        switch(eng->io.bg_mode) {
            case 0:
            case 1:
            case 3: cl("text")
            case 2:
            case 4: cl("affine")
            case 5: cl("extended")
            case 6:
                if (eng->num == 0) cl("large")
                else cl("none")
            default:
                cl("none")
        }
    }
    else {
        switch(eng->io.bg_mode) {
            case 0:
                cl("text")
            case 1:
            case 2:
                cl("affine")
            case 3:
            case 4:
            case 5:
                cl("extended")
            default:
                cl("none")
        }
    }
#undef cl
}

static void print_layer_info(core *th, PPU::ENG2D *eng, u32 bgnum, debugger_widget_textbox *tb)
{
    if (bgnum < 4) {
        auto *bg = &eng->BG[bgnum];
        tb->sprintf( "\n-BG%d:", bgnum);
        if (bg->enable) tb->sprintf( "on ");
        else tb->sprintf( "off");
        tb->sprintf( "  kind:");
        classify_bg_kind(th, eng, bgnum, &tb->contents);
        tb->sprintf( "  mosaic:%d  screen_size:%d  8bpp:%d", bg->enable,bg->mosaic_enable, bg->screen_size, bg->bpp8);
        tb->sprintf( "\n---hscroll:%d  vscroll:%d  mos.x,y:%d,%d  ", bg->hscroll, bg->vscroll, th->ppu.eng2d[0].mosaic.bg.hsize, th->ppu.eng2d[0].mosaic.bg.vsize);
        if (bgnum < 2) {
            tb->sprintf( "ext_palette:%d", bg->ext_pal_slot);
        }
        else {
            tb->sprintf( "disp_overflow:%d", bg->display_overflow);
        }
        tb->sprintf("  priority:%d", bg->priority);
    }
    else {
        tb->sprintf( "\n-OBJ  on:%d  mosaic:%d", eng->obj.enable, eng->mosaic.obj.enable);
        tb->sprintf( "\n---ext_palettes:%d  tile_1d:%d  bitmap_1d:%d", eng->io.obj.extended_palettes, eng->io.obj.tile.map_1d, eng->io.obj.bitmap.map_1d);
    }
}

static void pprint_irqs(debugger_widget_textbox *tb, u32 ie) {
    for (u32 i = 0; i < 23; i++) {
        bool bit = (ie >> i) & 1;
        if (!bit) continue;
#define CC(num, str) case num: tb->sprintf("\n" str); break
        switch (i) {
            CC(0, "VBlank");
            CC(1, "HBlank");
            CC(2, "VMatch");
            CC(3, "Timer0");
            CC(4, "Timer1");
            CC(5, "Timer2");
            CC(6, "Timer3");
            CC(7, "Serial");
            CC(8, "DMA0");
            CC(9, "DMA1");
            CC(10, "DMA2");
            CC(11, "DMA3");
            CC(12, "KEYPAD");
            CC(16, "IPC SYNC");
            CC(17, "IPC SEND EMPTY");
            CC(18, "IPC RECV NOT EMPTY");
            CC(19, "CART DATA READY");
            CC(21, "GFX FIFO");
            CC(23, "SPI");
            default:
            tb->sprintf("\nUnknown bit %d", i);
            break;
        }
    }
#undef CC
}

static void render_image_view_sys_info(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    //memset(ptr, 0, out_width * 4 * 10);
    debugger_widget_textbox *tb = &dview->options[0].textbox;
    tb->clear();
    for (u32 ppun = 0; ppun < 2; ppun++) {
        auto &eng = th->ppu.eng2d[ppun];
        tb->sprintf( "eng%c  display_mode:%d  bg_mode:%d  bg_ext_pal:%d", ppun == 0 ? 'A' : 'B', eng.io.display_mode, eng.io.bg_mode, eng.io.bg.extended_palettes);
        tb->sprintf( "\n");
        if (ppun ^ th->ppu.io.display_swap) tb->sprintf( "top   ");
        else tb->sprintf( "bottom");
        if (ppun == 0) tb->sprintf( "  do_3d:%d", eng.io.bg.do_3d);

        for (u32 bgnum = 0; bgnum < 5; bgnum++) {
            print_layer_info(th, &eng, bgnum, tb);
        }


        tb->sprintf( "\n\n");
    }

    // Now do VRAM mappings
    char mapstr[50];
    u32 mapaddr_start, mapaddr_end;
    for (u32 bnum = 0; bnum < 9; bnum++) {
        u32 mst = th->mem.vram.io.bank[bnum].mst;
        u32 ofs = th->mem.vram.io.bank[bnum].ofs;

        switch(bnum) {
            case 0:
                set_info_A(mapstr, mst, ofs, &mapaddr_start, &mapaddr_end);
                break;
            case 1:
                set_info_B(mapstr, mst, ofs, &mapaddr_start, &mapaddr_end);
                break;
            case 2:
                set_info_C(mapstr, mst, ofs, &mapaddr_start, &mapaddr_end);
                break;
            case 3:
                set_info_D(mapstr, mst, ofs, &mapaddr_start, &mapaddr_end);
                break;
            case 4:
                set_info_E(mapstr, mst, ofs, &mapaddr_start, &mapaddr_end);
                break;
            case 5:
                set_info_F(mapstr, mst, ofs, &mapaddr_start, &mapaddr_end);
                break;
            case 6:
                set_info_G(mapstr, mst, ofs, &mapaddr_start, &mapaddr_end);
                break;
            case 7:
                set_info_H(mapstr, mst, ofs, &mapaddr_start, &mapaddr_end);
                break;
            case 8:
                set_info_I(mapstr, mst, ofs, &mapaddr_start, &mapaddr_end);
                break;
        }
        tb->sprintf( "\nVRAM %c  MST:%d  OFS:%d  mapping:%s  start:%x  end:%x", 'A' + bnum, mst, ofs, mapstr, mapaddr_start, mapaddr_end);

    }
    tb->sprintf( "\n\nTimers ARM9:");
    for (u32 i = 0; i < 4; i++) {
        float period_f = ((float)th->timer9[i].reload_ticks / 33000000.0f);
        tb->sprintf("\n%d: %f", i, period_f);
    }

    tb->sprintf( "\n\nTimers ARM7:");
    for (u32 i = 0; i < 4; i++) {
        float period_f = ((float)th->timer7[i].reload_ticks / 33000000.0f);
        tb->sprintf("\n%d: %f", i, period_f);
    }

    tb->sprintf("\n\nInterrupts ARM9:");
    pprint_irqs(tb, th->io.arm9.IE);
    tb->sprintf("\n\nInterrupts ARM7:");
    pprint_irqs(tb, th->io.arm7.IE);

}

static void render_image_view_dispcap(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width)
{
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;

    debugger_widget_radiogroup *engrg = &dview->options[0].radiogroup;
    debugger_widget_textbox *tb = &dview->options[1].textbox;

    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    memset(outbuf, 0, out_width * 4 * 192);

    static const int csize[4][2] = {{128, 128}, {256, 64}, {256, 128}, {256, 192} };
    auto dc = th->ppu.io.DISPCAPCNT;

    tb->sprintf( "DISPCAP stats:");
    tb->sprintf( "\ncap_size:%d(%dx%d)   eva:%d  evb:%d", dc.capture_size, csize[dc.capture_size][0], csize[dc.capture_size][1], dc.eva, dc.evb);
    tb->sprintf( "\ncap_size:%d(%dx%d)", dc.capture_size, csize[dc.capture_size][0], csize[dc.capture_size][1]);

    tb->clear();
    for (u32 y = 0; y < 192; y++) {
        u32 *out_line = outbuf + (y * out_width);
        u16 *in_line = th->dbg_info.eng[0].line[y].dispcap_px;
        for (u32 x = 0; x < 256; x++) {
            out_line[x] = gba_to_screen(in_line[x]);
        }
    }
}

static void render_image_view_ppu_layers(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width)
{
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;
    debugger_widget_radiogroup *engrg = &dview->options[0].radiogroup;
    debugger_widget_radiogroup *layernum = &dview->options[1].radiogroup;
    debugger_widget_radiogroup *attrkind = &dview->options[2].radiogroup;
    debugger_widget_textbox *tb = &dview->options[3].textbox;
    debugger_widget_colorkey *key = &dview->options[4].colorkey;

    static const u32 mode_cols[4] = {0xFF0000FF, 0xFFFF00FF, 0xFF00FFFF, 0xFFFFFFFF};
    static const u32 bpp_cols[4] = {0xFF0000FF, 0xFF00FF00, 0xFFFF0000, 0xFFFFFFFF};
    static const char *bpp_name[4] = {"4bpp", "8bpp", "16bpp", "?"};
    static const char *mode_name[4] = {"Normal", "Translucent", "Window", "Bitmap"};

    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    memset(outbuf, 0, out_width * 4 * 192);

    tb->clear();
    auto &eng = th->ppu.eng2d[engrg->value];
    print_layer_info(th, &eng, layernum->value, tb);

    auto pick_line = [&](u32 yy) -> PPU::PX * {
        return (layernum->value < 4) ? th->dbg_info.eng[engrg->value].line[yy].bg[layernum->value].buf
                                     : th->dbg_info.eng[engrg->value].line[yy].sprite_buf;
    };
    if (iv->mouse_x >= 0 && iv->mouse_x < 256 && iv->mouse_y >= 0 && iv->mouse_y < 192) {
        PPU::PX p = pick_line(iv->mouse_y)[iv->mouse_x];
        tb->sprintf("\n--- pick (%d,%d) ---\nhas:%u  prio:%u  %s  mode:%s\ntransl:%u  mosaic:%u  color:0x%05x",
                    iv->mouse_x, iv->mouse_y, p.has, p.priority, bpp_name[p.dbg_bpp & 3], mode_name[p.dbg_mode & 3],
                    p.sp_translucent, p.sp_mosaic, p.color);
    }

    switch (attrkind->value) {
        case 1: key->set_title("Has"); key->add_item("pixel", 0xFFFFFFFF); key->add_item("empty", 0xFF000000); break;
        case 2: key->set_title("Priority");
            for (u32 pr = 0; pr < 4; pr++) { u32 v = static_cast<u32>(((pr + 1) / 5.0f) * 255.0f); char nm[16]; snprintf(nm, sizeof(nm), "prio %u", pr);
                key->add_item(nm, 0xFF000000 | (v << 16) | (v << 8) | v); }
            key->add_item("none", 0xFFFFFFFF); break;
        case 3: key->set_title("OBJ mode"); for (u32 m = 0; m < 4; m++) key->add_item(mode_name[m], mode_cols[m]); break;
        case 5: key->set_title("BPP"); for (u32 b = 0; b < 3; b++) key->add_item(bpp_name[b], bpp_cols[b]); break;
        default: key->set_title(""); break;
    }

    for (u32 y = 0; y < 192; y++) {
        //LINEBUFFER *lbuf = &th->re.out.linebuffer[y];
        u32 *out_line = outbuf + (y * out_width);
        PPU::PX *px_line;
        if (layernum->value < 4) {
            px_line = th->dbg_info.eng[engrg->value].line[y].bg[layernum->value].buf;
        }
        else {
            px_line = th->dbg_info.eng[engrg->value].line[y].sprite_buf;
        }
        for (u32 x = 0; x < 256; x++) {
            switch(attrkind->value) {
                case 0:
                    if (px_line[x].has) {
                        u32 c = px_line[x].color;
                        out_line[x] = nds_to_screen(c);
                    }
                    else {
                        out_line[x] = 0xFF000000;
                    }
                    break;
                case 1:
                    out_line[x] = 0xFF000000 | (px_line[x].has * 0xFFFFFF);
                    break;
                case 2: {
                    u32 v = px_line[x].priority + 1;
                    assert(px_line[x].priority < 5);
                    float f = ((float)v) / 5.0f;
                    f *= 255.0f;
                    v = (u32)f;
                    out_line[x] = v | (v << 8) | (v << 16) | 0xFF000000;
                    break; }
                case 3: {
                    if (px_line[x].has) {
                        out_line[x] = mode_cols[px_line[x].dbg_mode & 3];
                    }
                    break; }
                case 4: { // sp_translucent
                    if (px_line[x].sp_translucent) {
                        out_line[x] = 0xFFFFFFFF;
                    }
                    break; }
                case 5: { // BPP. 4=red, 8=green, 16=blue
                    if (px_line[x].has) {
                        out_line[x] = bpp_cols[px_line[x].dbg_bpp & 3];
                    }
                    break; }

            }
        }
    }
}


static inline u32 bgmap_c15to18(u32 color)
{
    u32 r = (color << 1) & 0x3E;
    u32 g = (color >> 4) & 0x3E;
    u32 b = (color >> 9) & 0x3E;
    return r | (g << 6) | (b << 12);
}

static inline u32 bgmap_bw(u32 index, u32 maxidx)
{
    if (index == 0) return 0xFF101010;
    u32 v = (index * 255) / maxidx;
    return 0xFF000000 | (v << 16) | (v << 8) | v;
}

enum bgmap_kind { BGK_TEXT, BGK_AFFINE, BGK_EXT_TILE, BGK_EXT_BMP8, BGK_EXT_BMPDC, BGK_NONE, BGK_3D };

static void render_image_view_bgmap(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width)
{
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;
    u32 eng_num = dview->options[0].radiogroup.value;
    u32 bgnum = dview->options[1].radiogroup.value;
    u32 bw = dview->options[2].radiogroup.value;
    debugger_widget_textbox *tb = &dview->options[3].textbox;

    auto &eng = th->ppu.eng2d[eng_num];
    auto &bg = eng.BG[bgnum];
    u32 mode = eng.io.bg_mode;

    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    memset(outbuf, 0, out_width * 4 * 1024);

    bgmap_kind kind;
    if (bgnum == 0) kind = (eng_num == 0 && eng.io.bg.do_3d) ? BGK_3D : BGK_TEXT;
    else if (bgnum == 1) kind = BGK_TEXT;
    else if (bgnum == 2) {
        switch (mode) { case 0: kind = BGK_TEXT; break; case 1: case 2: case 3: case 4: kind = BGK_AFFINE; break;
                        case 5: kind = bg.bpp8 ? (((bg.character_base_block >> 14) & 1) ? BGK_EXT_BMPDC : BGK_EXT_BMP8) : BGK_EXT_TILE; break;
                        default: kind = BGK_NONE; }
    } else {
        switch (mode) { case 0: kind = BGK_TEXT; break; case 2: kind = BGK_AFFINE; break;
                        case 3: case 4: case 5: kind = bg.bpp8 ? (((bg.character_base_block >> 14) & 1) ? BGK_EXT_BMPDC : BGK_EXT_BMP8) : BGK_EXT_TILE; break;
                        default: kind = BGK_NONE; }
    }

    static constexpr i32 sxm[4] = {0, 2048, 0, 2048};
    static constexpr i32 sym[4] = {0, 0, 2048, 4096};
    u32 expal_slot = bgnum | (bg.ext_pal_slot << 1);
    u32 W = 0, H = 0;
    tb->clear();

    auto pal8 = [&](u32 index, u32 palette, u32 slot) -> u32 {
        u32 c = eng.io.bg.extended_palettes ? eng.read_pram_bg_ext<2>(slot, palette << 9 | index << 1)
                                            : eng.read_pram_bg<2>(index << 1);
        return 0xFF000000 | nds_to_screen(bgmap_c15to18(c));
    };

    if (kind == BGK_TEXT) {
        W = ((bg.screen_size & 1) ? 64u : 32u) * 8;
        H = ((bg.screen_size & 2) ? 64u : 32u) * 8;
        u32 screen_base = eng.io.bg.screen_base + bg.screen_base_block;
        u32 tile_base = bg.character_base_block + eng.io.bg.character_base;
        for (u32 py = 0; py < H; py++) {
            u32 *out_line = outbuf + py * out_width;
            for (u32 px = 0; px < W; px++) {
                u32 tx = px >> 3, ty = py >> 3;
                u32 sx = (tx >> 5) & 1, sy = (ty >> 5) & 1;
                u32 base = screen_base + static_cast<u32>(sx * sxm[bg.screen_size]) + static_cast<u32>(sy * sym[bg.screen_size]) + (ty & 31) * 64;
                u16 enc = static_cast<u16>(eng.read_vram_bg<2>(base + (tx & 31) * 2));
                u32 number = enc & 0x3FF, palette = enc >> 12;
                u32 col = (px & 7) ^ (((enc >> 10) & 1) * 7);
                u32 row = (py & 7) ^ (((enc >> 11) & 1) * 7);
                u32 index, maxidx, c;
                if (bg.bpp8) {
                    index = static_cast<u32>(eng.read_vram_bg<1>(tile_base + number * 64 + row * 8 + col)); maxidx = 255;
                    c = index ? pal8(index, palette, expal_slot) : 0xFF000000;
                } else {
                    u32 nib = static_cast<u32>(eng.read_vram_bg<1>(tile_base + number * 32 + row * 4 + (col >> 1)));
                    index = (col & 1) ? (nib >> 4) : (nib & 15); maxidx = 15;
                    c = index ? (0xFF000000 | nds_to_screen(bgmap_c15to18(eng.read_pram_bg<2>(palette << 5 | index << 1)))) : 0xFF000000;
                }
                out_line[px] = bw ? bgmap_bw(index, maxidx) : c;
            }
        }
        tb->sprintf("TEXT BG%u eng%c  mode:%u  bpp:%c  %ux%u\nscrn_base:%05x char_base:%05x\nextpal:%u slot:%u null:%u\nscroll:%u,%u prio:%u en:%u",
            bgnum, eng_num ? 'B' : 'A', mode, bg.bpp8 ? '8' : '4', W, H,
            screen_base, tile_base, eng.io.bg.extended_palettes, expal_slot,
            eng.memp.bg_extended_palette[expal_slot & 3] == nullptr, bg.hscroll, bg.vscroll, bg.priority, bg.enable);
    }
    else if (kind == BGK_EXT_TILE) {
        u32 size = 128u << bg.screen_size; W = H = size;
        u32 bw_tiles = 16u << bg.screen_size;
        u32 map_base = eng.io.bg.screen_base + bg.screen_base_block;
        u32 tile_base = eng.io.bg.character_base + bg.character_base_block;
        for (u32 py = 0; py < H; py++) {
            u32 *out_line = outbuf + py * out_width;
            for (u32 px = 0; px < W; px++) {
                u32 tx = px >> 3, ty = py >> 3;
                u16 enc = static_cast<u16>(eng.read_vram_bg<2>(map_base + (ty * bw_tiles + tx) * 2));
                u32 number = enc & 0x3FF, palette = enc >> 12;
                u32 col = (px & 7) ^ (((enc >> 10) & 1) * 7);
                u32 row = (py & 7) ^ (((enc >> 11) & 1) * 7);
                u32 index = static_cast<u32>(eng.read_vram_bg<1>(tile_base + number * 64 + row * 8 + col));
                u32 c = index ? pal8(index, palette, bgnum) : 0xFF000000;
                out_line[px] = bw ? bgmap_bw(index, 255) : c;
            }
        }
        tb->sprintf("EXT-TILE BG%u eng%c  mode:%u  %ux%u\nmap_base:%05x char_base:%05x\nextpal:%u slot:%u null:%u prio:%u en:%u",
            bgnum, eng_num ? 'B' : 'A', mode, W, H, map_base, tile_base, eng.io.bg.extended_palettes, bgnum,
            eng.memp.bg_extended_palette[bgnum & 3] == nullptr, bg.priority, bg.enable);
    }
    else if (kind == BGK_AFFINE) {
        W = H = 128u << bg.screen_size;
        u32 bw_tiles = 16u << bg.screen_size;
        u32 map_base = eng.io.bg.screen_base + bg.screen_base_block;
        u32 tile_base = eng.io.bg.character_base + bg.character_base_block;
        for (u32 py = 0; py < H; py++) {
            u32 *out_line = outbuf + py * out_width;
            for (u32 px = 0; px < W; px++) {
                u32 number = static_cast<u32>(eng.read_vram_bg<1>(map_base + (py >> 3) * bw_tiles + (px >> 3)));
                u32 index = static_cast<u32>(eng.read_vram_bg<1>(tile_base + number * 64 + (py & 7) * 8 + (px & 7)));
                u32 c = index ? (0xFF000000 | nds_to_screen(bgmap_c15to18(eng.read_pram_bg<2>(index << 1)))) : 0xFF000000;
                out_line[px] = bw ? bgmap_bw(index, 255) : c;
            }
        }
        tb->sprintf("AFFINE BG%u eng%c  mode:%u  %ux%u\nmap_base:%05x char_base:%05x\nprio:%u en:%u",
            bgnum, eng_num ? 'B' : 'A', mode, W, H, map_base, tile_base, bg.priority, bg.enable);
    }
    else if (kind == BGK_EXT_BMP8 || kind == BGK_EXT_BMPDC) {
        static constexpr i32 szt[4][2] = {{128, 128}, {256, 256}, {512, 256}, {512, 512}};
        W = szt[bg.screen_size][0]; H = szt[bg.screen_size][1];
        u32 base = bg.screen_base_block;
        for (u32 py = 0; py < H; py++) {
            u32 *out_line = outbuf + py * out_width;
            for (u32 px = 0; px < W; px++) {
                u32 c;
                if (kind == BGK_EXT_BMPDC) {
                    u16 v = static_cast<u16>(eng.read_vram_bg<2>(base + (py * W + px) * 2));
                    c = (v & 0x8000) ? (0xFF000000 | nds_to_screen(bgmap_c15to18(v))) : 0xFF000000;
                    out_line[px] = bw ? ((v & 0x8000) ? 0xFFFFFFFF : 0xFF101010) : c;
                } else {
                    u32 index = static_cast<u32>(eng.read_vram_bg<1>(base + py * W + px));
                    c = index ? (0xFF000000 | nds_to_screen(bgmap_c15to18(eng.read_pram_bg<2>(index << 1)))) : 0xFF000000;
                    out_line[px] = bw ? bgmap_bw(index, 255) : c;
                }
            }
        }
        tb->sprintf("EXT-BMP%s BG%u eng%c  mode:%u  %ux%u\nbase:%05x prio:%u en:%u",
            kind == BGK_EXT_BMPDC ? "(direct)" : "8", bgnum, eng_num ? 'B' : 'A', mode, W, H, base, bg.priority, bg.enable);
    }
    else {
        W = H = 64;
        tb->sprintf("BG%u eng%c mode:%u: %s\n(no tilemap for this layer kind)",
            bgnum, eng_num ? 'B' : 'A', mode, kind == BGK_3D ? "3D layer" : "disabled/none");
    }

    if (W == 0) { W = 64; H = 64; }
    iv->viewport.p[1].x = static_cast<i32>(W);
    iv->viewport.p[1].y = static_cast<i32>(H);
}

static void render_image_view_re_attr(debugger_interface *dbgr, debugger_view *dview, void *ptr, u32 out_width) {
    auto *th = static_cast<core *>(ptr);
    if (th->clock.master_frame == 0) return;
    debugger_widget_radiogroup *attr_kind = &dview->options[0].radiogroup;

    u32 tm_colors[8] = {
            0xFF000000, // no texture/color
            0xFFFF0000, // color 1, blue. single tri / untextured
            0xFF0000FF, // color 2, red. single quad / modulation
            0xFF00FF00, // color 3, green. triangle strip / decal
            0xFFFFFF00, // color 4, teal. quad strip / toon
            0xFFFF00FF, // color 5, purple / highlight
            0xFF00FFFF, // color 6, yellow / shadow
            0xFFFFFFFF, // color 7, white
    };

    debugger_widget_colorkey *colorkey = &dview->options[1].colorkey;

    switch(attr_kind->value) {
        case 0: // Texture format
            colorkey->set_title("Texture Format");
            colorkey->add_item("No texture", tm_colors[0]);
            colorkey->add_item("A3I5", tm_colors[1]);
            colorkey->add_item("2bpp", tm_colors[2]);
            colorkey->add_item("4bpp", tm_colors[3]);
            colorkey->add_item("8bpp", tm_colors[4]);
            colorkey->add_item("Compressed", tm_colors[5]);
            colorkey->add_item("A5I3", tm_colors[6]);
            colorkey->add_item("Direct color", tm_colors[7]);
            break;
        case 1: // Vertex submit mode
            colorkey->set_title("Vertex submission mode");
            colorkey->add_item("Triangle", tm_colors[1]);
            colorkey->add_item("Quad", tm_colors[2]);
            colorkey->add_item("Triangle strip", tm_colors[3]);
            colorkey->add_item("Quad strip", tm_colors[4]);
            break;
        case 2: // Pixel shading mode
            colorkey->set_title("Pixel shading mode");
            colorkey->add_item("Untextured", tm_colors[1]);
            colorkey->add_item("Modulation", tm_colors[2]);
            colorkey->add_item("Decal", tm_colors[3]);
            colorkey->add_item("Toon", tm_colors[4]);
            colorkey->add_item("Highlight", tm_colors[5]);
            colorkey->add_item("Shadow", tm_colors[6]);
            break;
    }

    image_view *iv = &dview->image;
    iv->draw_which_buf ^= 1;
    u32 *outbuf = static_cast<u32 *>(iv->img_buf[iv->draw_which_buf].ptr);
    memset(outbuf, 0, out_width * 4 * 192);

    for (u32 y = 0; y < 192; y++) {
        auto *lbuf = &th->re.out.linebuffer[y];
        u32 *out_line = outbuf + (y * out_width);
        for (u32 x = 0; x < 256; x++) {
            switch(attr_kind->value) {
                case 0: {
                    auto tp = lbuf->tex_param[x];
                    out_line[x] = tm_colors[tp.format];
                    break; }
                case 1: {
                    auto ea = lbuf->extra_attr[x];
                    if (ea.has_px)
                        out_line[x] = tm_colors[ea.vertex_mode];
                    break; }
                case 2: {
                    auto ea = lbuf->extra_attr[x];
                    if (ea.has_px)
                        out_line[x] = tm_colors[ea.shading_mode];
                    break; }
                default:
                    printf("\n!?");
            }
        }
    }
}

static void setup_cpu_trace(debugger_interface *dbgr, core *th)
{

    cvec_ptr p = dbgr->make_view(dview_trace);
    debugger_view *dview = &p.get();
    trace_view *tv = &dview->trace;
    snprintf(tv->name, sizeof(tv->name), "Trace");
    tv->add_col("Arch", 5);
    tv->add_col("Cycle#", 10);
    tv->add_col("Addr", 8);
    tv->add_col("Opcode", 8);
    tv->add_col("Disassembly", 45);
    tv->add_col("Context", 32);
    tv->autoscroll = 1;
    tv->display_end_top = 0;

    th->arm7.dbg.tvptr = tv;
    th->arm9.dbg.tvptr = tv;
}

static void setup_dbglog(debugger_interface *dbgr, core *th)
{
    cvec_ptr p = dbgr->make_view(dview_dbglog);
    debugger_view *dview = &p.get();
    dbglog_view &dv = dview->dbglog;
    th->dbg.dvptr = &dv;
    snprintf(dv.name, sizeof(dv.name), "Trace");
    dv.has_extra = true;

    dbglog_category_node &root = dv.get_category_root();
    root.children.reserve(10);
    dbglog_category_node &arm7 = root.add_node(dv, "ARM7TDMI", nullptr, 0, 0);
    arm7.children.reserve(10);
    arm7.add_node(dv, "Instruction Trace", "ARM7", NDS_CAT_ARM7_INSTRUCTION, 0x80FF80);
    th->arm7.dbg.dvptr = &dv;
    th->arm7.dbg.dv_id = NDS_CAT_ARM7_INSTRUCTION;
    arm7.add_node(dv, "Halt", "ARM7.H", NDS_CAT_ARM7_HALT, 0xA0AF80);

    dbglog_category_node &arm9 = root.add_node(dv, "ARM946ES", nullptr, 0, 0);
    arm9.children.reserve(10);
    arm9.add_node(dv, "Instruction Trace", "ARM9", NDS_CAT_ARM9_INSTRUCTION, 0x8080FF);
    th->arm9.dbg.dvptr = &dv;
    th->arm9.dbg.dv_id = NDS_CAT_ARM9_INSTRUCTION;
    dbglog_category_node &cart = root.add_node(dv, "Cart", nullptr, 0, 0);
    cart.children.reserve(10);
    cart.add_node(dv, "Read Start", "Cart.read", NDS_CAT_CART_READ_START, 0xFFFFFF);
    cart.add_node(dv, "Read Complete", "Cart.read.", NDS_CAT_CART_READ_COMPLETE, 0xFFFFFF);

    dbglog_category_node &dma = root.add_node(dv, "DMA", nullptr, 0, 0);
    dma.children.reserve(10);
    dma.add_node(dv, "DMA Start", "dma.start", NDS_CAT_DMA_START, 0xFFFFFF);

    dbglog_category_node &ppu = root.add_node(dv, "PPU", nullptr, 0, 0);
    ppu.children.reserve(10);
    ppu.add_node(dv, "Register Writes", "PPU.regw", NDS_CAT_PPU_REG_WRITE, 0xFFFFFF);
    ppu.add_node(dv, "BG mode changes", "PPU.BG+", NDS_CAT_PPU_BG_MODE, 0xFFFFFF);
    ppu.add_node(dv, "Misc.", "PPU.misc", NDS_CAT_PPU_MISC, 0xFFFFFF);
}


static void setup_image_view_re_wireframe(core *th, debugger_interface *dbgr)
{
    debugger_view *dview;
    th->dbg.image_views.re_wireframe = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.re_wireframe.get();
    image_view *iv = &dview->image;

    iv->width = 256;
    iv->height = 192;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){ 0, 0 };
    iv->viewport.p[1] = (ivec2){ 256, 192 };

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_re_wireframe;

    snprintf(iv->label, sizeof(iv->label), "RE Wireframe");

    debugger_widgets_add_textbox(dview->options, "# poly:0", 1);

}

static void setup_image_view_dispcap(core *th, debugger_interface *dbgr) {
    debugger_view *dview;
    th->dbg.image_views.dispcap = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.dispcap.get();
    image_view *iv = &dview->image;

    iv->width = 256;
    iv->height = 192;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2) {0, 0};
    iv->viewport.p[1] = (ivec2) {256, 192};

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_dispcap;
    snprintf(iv->label, sizeof(iv->label), "DISPCAP view");

    debugger_widget &rg = debugger_widgets_add_radiogroup(dview->options, "Eng", 1, 0, 0);
    rg.radiogroup.add_button("EngA", 0, 1);
    rg.radiogroup.add_button("EngB", 1, 1);
    debugger_widgets_add_textbox(dview->options, "Default!", 0);
}

static void setup_image_view_ppu_layers(core *th, debugger_interface *dbgr)
{
    debugger_view *dview;
    th->dbg.image_views.ppu_layers = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.ppu_layers.get();
    image_view *iv = &dview->image;

    iv->width = 256;
    iv->height = 192;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){ 0, 0 };
    iv->viewport.p[1] = (ivec2){ 256, 192 };

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_ppu_layers;
    snprintf(iv->label, sizeof(iv->label), "PPU Layer View");

    debugger_widget *rg = &debugger_widgets_add_radiogroup(dview->options, "Eng", 1, 0, 0);
    rg->radiogroup.add_button("EngA", 0, 1);
    rg->radiogroup.add_button("EngB", 1, 1);

    rg = &debugger_widgets_add_radiogroup(dview->options, "Layer", 1, 0, 0);
    rg->radiogroup.add_button("BG0", 0, 1);
    rg->radiogroup.add_button("BG1", 1, 1);
    rg->radiogroup.add_button("BG2", 2, 1);
    rg->radiogroup.add_button("BG3", 3, 1);
    rg->radiogroup.add_button("OBJ", 4, 1);

    rg = &debugger_widgets_add_radiogroup(dview->options, "View", 1, 0, 0);
    rg->radiogroup.add_button("RGB", 0, 1);
    rg->radiogroup.add_button("Has", 1, 1);
    rg->radiogroup.add_button("Priority", 2, 1);
    rg->radiogroup.add_button("Mode", 3, 1);
    rg->radiogroup.add_button("Sp.Trnslcnt.", 4, 0);
    rg->radiogroup.add_button("BPP", 5, 1);

    debugger_widgets_add_textbox(dview->options, "Layer Info", 0);
    debugger_widgets_add_color_key(dview->options, "Key", 1);
    dview->options[3].post = true;
    dview->options[4].post = true;
}

static void setup_image_view_bgmap(core *th, debugger_interface *dbgr)
{
    debugger_view *dview;
    th->dbg.image_views.bgmap = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.bgmap.get();
    image_view *iv = &dview->image;

    iv->width = 1024;
    iv->height = 1024;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){0, 0};
    iv->viewport.p[1] = (ivec2){512, 512};

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_bgmap;
    snprintf(iv->label, sizeof(iv->label), "BG Tilemap View");

    debugger_widget *rg = &debugger_widgets_add_radiogroup(dview->options, "Eng", 1, 0, 0);
    rg->radiogroup.add_button("EngA", 0, 1);
    rg->radiogroup.add_button("EngB", 1, 1);

    rg = &debugger_widgets_add_radiogroup(dview->options, "BG", 1, 0, 0);
    rg->radiogroup.add_button("BG0", 0, 1);
    rg->radiogroup.add_button("BG1", 1, 1);
    rg->radiogroup.add_button("BG2", 2, 1);
    rg->radiogroup.add_button("BG3", 3, 1);

    rg = &debugger_widgets_add_radiogroup(dview->options, "Color", 1, 0, 0);
    rg->radiogroup.add_button("Correct", 0, 1);
    rg->radiogroup.add_button("B&W", 1, 1);

    debugger_widgets_add_textbox(dview->options, "Tilemap Info", 0);
}

static void setup_image_view_ppu_info(core *th, debugger_interface *dbgr)
{
    debugger_view *dview;
    th->dbg.image_views.ppu_info = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.ppu_info.get();
    image_view *iv = &dview->image;

    iv->width = 10;
    iv->height = 10;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){ 0, 0 };
    iv->viewport.p[1] = (ivec2){ 10, 10 };

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_sys_info;

    snprintf(iv->label, sizeof(iv->label), "Sys Info View");

    debugger_widgets_add_textbox(dview->options, "blah!", 1);
}

static void setup_image_view_re_attr(core *th, debugger_interface *dbgr)
{
    debugger_view *dview;
    th->dbg.image_views.re_attr = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.re_attr.get();
    image_view *iv = &dview->image;

    iv->width = 256;
    iv->height = 192;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){ 0, 0 };
    iv->viewport.p[1] = (ivec2){ 256, 192 };

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_re_attr;

    snprintf(iv->label, sizeof(iv->label), "RE Attr View");

    debugger_widget *rg = &debugger_widgets_add_radiogroup(dview->options, "Attr. to show", 1, 0, 1);
    rg->radiogroup.add_button("Texture Format", 0, 1);
    rg->radiogroup.add_button("Vertex Submit Mode", 1, 1);
    rg->radiogroup.add_button("Pixel Shading Mode", 2, 0);
    debugger_widgets_add_color_key(dview->options, "Key", 1);
}

static void setup_image_view_debug_cam(core *th, debugger_interface *dbgr) {
    debugger_view *dview;
    th->dbg.image_views.debug_cam = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.debug_cam.get();
    image_view *iv = &dview->image;

    iv->width = 256;
    iv->height = 192;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){ 0, 0 };
    iv->viewport.p[1] = (ivec2){ 256, 192 };

    iv->FPS_controls.enable = true;

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_debug_cam;
    snprintf(iv->label, sizeof(iv->label), "Debug Cam");

    debugger_widget *rg = &debugger_widgets_add_radiogroup(dview->options, "Display", 1, 0, 1);
    rg->radiogroup.add_button("Backbuffer", 0, 1);
    rg->radiogroup.add_button("Depth", 1, 1);
    rg->radiogroup.add_button("Final", 2, 1);
    rg = &debugger_widgets_add_radiogroup(dview->options, "Pick by", 1, 0, 1);
    rg->radiogroup.add_button("Pixel", 0, 1);
    rg->radiogroup.add_button("Polygon", 1, 1);
    debugger_widgets_add_checkbox(dview->options, "Wireframe", true, false, 1);
    debugger_widgets_add_textbox(dview->options, "WASD+drag to fly. Click a poly to select.", 0);
}

static void setup_image_view_render_inspect(core *th, debugger_interface *dbgr)
{
    debugger_view *dview;
    th->dbg.image_views.render_inspect = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.render_inspect.get();
    image_view *iv = &dview->image;

    iv->width = 256;
    iv->height = 192;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){0, 0};
    iv->viewport.p[1] = (ivec2){256, 192};

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_render_inspect;
    snprintf(iv->label, sizeof(iv->label), "Render Inspector");

    debugger_widget *rg = &debugger_widgets_add_radiogroup(dview->options, "Display", 1, 0, 1);
    rg->radiogroup.add_button("Backbuffer", 0, 1);
    rg->radiogroup.add_button("Depth", 1, 1);
    rg->radiogroup.add_button("Final", 2, 1);
    rg = &debugger_widgets_add_radiogroup(dview->options, "Pick by", 1, 0, 1);
    rg->radiogroup.add_button("Pixel", 0, 1);
    rg->radiogroup.add_button("Polygon", 1, 1);
    debugger_widgets_add_checkbox(dview->options, "Wireframe", true, false, 1);
    debugger_widgets_add_textbox(dview->options, "Click a polygon to inspect.", 0);
}

static void setup_image_view_tex_inspect(core *th, debugger_interface *dbgr)
{
    debugger_view *dview;
    th->dbg.image_views.tex_inspect = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.tex_inspect.get();
    image_view *iv = &dview->image;

    iv->width = 256;
    iv->height = 256;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){0, 0};
    iv->viewport.p[1] = (ivec2){256, 256};

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_tex_inspect;
    snprintf(iv->label, sizeof(iv->label), "Texture Inspector");

    debugger_widgets_add_textbox(dview->options, "Linked to Render Inspector selection.", 1);
}

static void setup_image_view_re_output(core *th, debugger_interface *dbgr)
{
    debugger_view *dview;
    th->dbg.image_views.re_output = dbgr->make_view(dview_image);
    dview = &th->dbg.image_views.re_output.get();
    image_view *iv = &dview->image;

    iv->width = 256;
    iv->height = 192;
    iv->viewport.exists = true;
    iv->viewport.enabled = true;
    iv->viewport.p[0] = (ivec2){ 0, 0 };
    iv->viewport.p[1] = (ivec2){ 256, 192 };

    iv->update_func.ptr = th;
    iv->update_func.func = &render_image_view_re_output;
    snprintf(iv->label, sizeof(iv->label), "RE Raw Output");
}


static const char *NDS_POLY_FMT[8] = {"none", "A3I5", "2bpp", "4bpp", "8bpp", "cmp", "A5I3", "direct"};

static void populate_command_list_poly(debugger_interface *, debugger_view *dview, void *ptr, u32)
{
    auto *th = static_cast<core *>(ptr);
    auto &insp = th->ge.inspect;
    auto *buf = &th->ge.buffers[th->ge.ge_has_buffer ^ 1];
    command_list_view &cl = dview->command_list;

    u32 n = buf->polygon_index < NDS_INSPECT_MAX_POLY ? buf->polygon_index : NDS_INSPECT_MAX_POLY;
    cl.category_names = NDS_POLY_FMT;
    cl.num_categories = 8;
    cl.disabled.resize(n);
    cl.entries.resize(n);

    if (cl.generation != insp.cl_gen) {
        for (u32 k = 0; k < n; k++) insp.disabled[k] = cl.disabled[k];
        insp.gen++;
        insp.cl_gen = cl.generation;
    } else {
        for (u32 k = 0; k < n; k++) cl.disabled[k] = insp.disabled[k];
    }

    if (cl.sel_index != insp.cl_sel) insp.sel_poly = cl.sel_index;
    else if (insp.sel_poly != cl.sel_index) cl.sel_index = insp.sel_poly;
    insp.cl_sel = cl.sel_index;

    for (u32 k = 0; k < n; k++) {
        auto *p = &buf->polygon[k];
        command_list_entry &e = cl.entries[k];
        e.index = k;
        e.category = p->tex_param.format & 7;
        snprintf(e.text, sizeof(e.text), "%s  a%u id%u v%u",
                 p->is_translucent ? "T" : "O", p->attr.alpha, p->attr.poly_id, p->vertex_list.len);
    }
}

static void setup_command_list_poly(core *th, debugger_interface *dbgr)
{
    th->dbg.poly_list = dbgr->make_view(dview_command_list);
    command_list_view &cl = th->dbg.poly_list.get().command_list;
    snprintf(cl.label, sizeof(cl.label), "Polygon Inspector");
    cl.update_func.ptr = th;
    cl.update_func.func = &populate_command_list_poly;
}

void core::setup_debugger_interface(debugger_interface &intf) {
    dbg.interface = &intf;
    auto *dbgr = dbg.interface;

    dbgr->supported_by_core = true;
    dbgr->smallest_step = 1;
    dbgr->views.reserve(30);

    //setup_cpu_trace(dbgr, th);

    setup_dbglog(dbgr, this);
    setup_image_view_debug_cam(this, dbgr);
    setup_image_view_render_inspect(this, dbgr);
    setup_image_view_tex_inspect(this, dbgr);
    setup_command_list_poly(this, dbgr);
    setup_image_view_re_output(this, dbgr);
    setup_image_view_re_wireframe(this, dbgr);
    setup_image_view_re_attr(this, dbgr);
    setup_image_view_palettes(this, dbgr);
    setup_image_view_ppu_info(this, dbgr);
    setup_image_view_ppu_layers(this, dbgr);
    setup_image_view_bgmap(this, dbgr);
    setup_image_view_dispcap(this, dbgr);
}
}