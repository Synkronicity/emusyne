//
// Created by . on 2/15/25.
//
#include <cassert>
#include <cstdlib>

#include "pixel_helpers.h"
#include "../ps1_bus.h"
#include "ps1_gpu.h"

#include "helpers/multisize_memaccess.h"

//#define LOG_GP0
//#define DBG_GP0

namespace PS1 {
void core::setup_dotclock()
{
    if (gpu.io.GPUSTAT.hres2) {
        gpu.out_hres = 384; // max 384 pixels
        gpu.dotclock_divider = 7; // 6.9xxxx is correct
    }
    else {
        static constexpr u32 table[4] = {256, 320, 512, 640};
        static constexpr u32 table_dotclock[4] = { 10, 8, 5, 4};
        gpu.out_hres = table[gpu.io.GPUSTAT.hres1];
        gpu.dotclock_divider = table_dotclock[gpu.io.GPUSTAT.hres1];;
    }
    u32 cycles_per_line = 3413; // NTSC. 3406 PAL

    clock.dot.horizontal_px = cycles_per_line / gpu.dotclock_divider;
    clock.dot.vertical_px = gpu.display_line_end - gpu.display_line_start;
    //printf("\n%dx%d vs. %d:", clock.dot.horizontal_px, clock.dot.vertical_px, gpu.out_hres);

    clock.dot.ratio.cpu_to_gpu = static_cast<float>(clock.timing.gpu.hz) / static_cast<float>(clock.timing.cpu.hz);
    clock.dot.ratio.cpu_to_dotclock = clock.dot.ratio.cpu_to_gpu / gpu.dotclock_divider;
}

void core::dotclock_change()
{
    clock.dot.start.value = dotclock();
    clock.dot.start.time = clock_current();
    setup_dotclock();
}


}

namespace PS1::GPU {

void TEXTURE_SAMPLER::mk_new(u32 page_x_in, u32 page_y_in, u32 clut_addr_in, core *bus)
{
    page_x = (page_x_in & 0x0F) << 6; // * 64
    page_y = (page_y_in & 1) * 256;
    base_addr = (page_y * 2048) + (page_x * 2);
    clut_addr = clut_addr_in;
    VRAM = bus->VRAM;
}

#define R_GPUSTAT 0
#define R_GPUPLAYING 1
#define R_GPUQUIT 2
#define R_GPUGP1 3
#define R_GPUREAD 4
#define R_LASTUSED 23

core::core(PS1::core *parent) : bus(parent)
{
    display_horiz_start = 0x200;
    display_horiz_end = 0xC00;
    display_line_start = 0x10;
    display_line_end = 0x100;
    handle_gp0 = &core::gp0_cmd<false>;
}

void core::dbg_attr_ensure()
{
    if (!dbg.buf.cmd) {
        constexpr u32 N = 1024 * 512;
        dbg.buf.cmd = static_cast<u8 *>(calloc(N, 1));
        dbg.buf.clut = static_cast<u32 *>(calloc(N, 4));
        dbg.buf.uv = static_cast<u16 *>(calloc(N, 2));
        dbg.buf.texel = static_cast<u32 *>(calloc(N, 4));
        dbg.buf.xy_depth = static_cast<u32 *>(calloc(N, 4));
        dbg.buf.first_color = static_cast<u32 *>(calloc(N, 4));
        dbg.buf.clut_sample = static_cast<u16 *>(calloc(N, 2));
        dbg.buf.clutaddr = static_cast<u32 *>(calloc(N, 4));
    }
    dbg_attr = true;
}

void core::dbg_decode_texture(u32 texpage, u32 clut, u16 *out, u32 W, u32 H)
{
    TEXTURE_SAMPLER save_gts = gts;
    bool save_attr = dbg_attr; dbg_attr = false;
    u32 swx = tx_win_x_mask, swy = tx_win_y_mask;
    tx_win_x_mask = tx_win_y_mask = 0;
    get_texture_sampler_from_texpage_and_palette<false>(texpage, clut);
    for (u32 y = 0; y < H; y++)
        for (u32 x = 0; x < W; x++)
            out[y * W + x] = (this->*gts.sample)(static_cast<i32>(x), static_cast<i32>(y));
    tx_win_x_mask = swx; tx_win_y_mask = swy;
    gts = save_gts; dbg_attr = save_attr;
}

void core::unready_cmd()
{
    //static u32 e = 0;
    //e++;
    //printf("\nUNREADY CMD %d", e);
    io.GPUSTAT.ready_recv_cmd = 0;
    //printf("\nUready CMD GPUSTAT:%08x", io.GPUSTAT.u);
}

template<bool inspect>
void core::cmd02_quick_rect()
{
    u32 ysize = (CMD[2] >> 16) & 511;
    u32 xsize = (CMD[2]) & 1023;
    u32 BGR = BGR24to15(CMD[0] & 0xFFFFFF) & 0x7FFF;
    u32 start_y = (CMD[1] >> 16) & 511;
    u32 start_x = (CMD[1]) & 0x3F0;
    xsize = (xsize + 15) & 0xFFF0;
    //if (xsize != 0x400)
//        xsize--;
    if ((xsize == 0) || (ysize == 0)) return;
    //printf("\nCMD02 QUCICKRECT, ")

    u32 end_x = start_x + xsize;
    u32 end_y = start_y + ysize;
    //printf("\nX:%d  Y:%d  XS:%d  YS:%d", start_x, start_y, xsize, ysize);

    //if (LOG_DRAW_QUADS) console.log('QUICKRECT! COLOR', hex4(BGR), 'X Y', start_x, start_y, 'SZ X SZ Y', xsize, ysize);
    if (!inspect || !inspect_skip()) {
        for (u32 y = start_y; y < end_y; y++) {
            for (u32 x = start_x; x < end_x; x++) {
                //if ((x >= draw_area_left) && (x < draw_area_right) && (y >= draw_area_top) && (y < draw_area_bottom)) {
                    u32 ax = x & 1023;
                    u32 ay = y & 511;
                    u32 addr = (2048 * ay) + (ax * 2);
                    cW16(VRAM, addr & 0xFFFFF, BGR);
                    if constexpr (inspect) set_cmd_px(y, x);
                //}
            }
        }
    }
    if constexpr (inspect) {
        if (rec && !rec->empty()) {
            auto &r = rec->back(); r.nverts = 4; r.first_color = CMD[0] & 0xFFFFFF;
            r.vx[0] = static_cast<i16>(start_x); r.vy[0] = static_cast<i16>(start_y); r.vx[1] = static_cast<i16>(end_x); r.vy[1] = static_cast<i16>(start_y);
            r.vx[2] = static_cast<i16>(end_x); r.vy[2] = static_cast<i16>(end_y); r.vx[3] = static_cast<i16>(start_x); r.vy[3] = static_cast<i16>(end_y);
        }
    }
}

static inline i32 mksigned11(u32 v)
{
    return sign_extend<11>(v);
}

template<bool inspect>
u16 core::sample_tex_4bit(i32 u, i32 v)
{
    uv_coords<inspect>(u, v);
    u32 addr = gts.base_addr;
    addr += v*2048; // 2048 bytes per line
    addr += u >> 1; // half of x, since we are 4-bit
    u32 d = gts.VRAM[addr & 0xFFFFF];
    if ((u & 1) == 0) d &= 0x0F;
    else d = (d & 0xF0) >> 4;

    if constexpr (inspect) {
        if (dbg_attr) { dbg.smp.has = 0x80000000; dbg.smp.y = addr >> 11; dbg.smp.x = (addr >> 1) % 2048; dbg.smp.val = d; dbg.smp.depth = 4; }
    }
    addr = (gts.clut_addr + (d*2));
    u16 r = cR16(gts.VRAM, addr & 0xFFFFF);
    if constexpr (inspect) {
        if (dbg_attr) dbg.smp.clut_sample = r;
    }
    return r;
}

template<bool inspect>
u16 core::sample_tex_8bit(i32 u, i32 v)
{
    uv_coords<inspect>(u, v);
    u32 addr = (gts.base_addr + (v<<11) + u);
    u32 d = cR8(gts.VRAM, addr);

    u16 r = cR16(gts.VRAM, (gts.clut_addr + (d*2)) & 0xFFFFF);
    if constexpr (inspect) {
        if (dbg_attr) { dbg.smp.has = 0x80000000; dbg.smp.y = addr >> 11; dbg.smp.x = (addr >> 1) % 1024; dbg.smp.val = d; dbg.smp.depth = 8; dbg.smp.clut_sample = r; }
    }
    return r;
}

template<bool inspect>
void core::uv_coords(i32 &u, i32 &v) {

    u &= 0xFF;
    v &= 0xFF;
    u = (u & ~tx_win_x_mask) | (tx_win_x_mask & tx_win_x_offset);
    v = (v & ~tx_win_y_mask) | (tx_win_y_mask & tx_win_y_offset);
    if constexpr (inspect) {
        if (dbg_attr) dbg.smp.uv = (v << 8) | u;
    }
}

template<bool inspect>
u16 core::sample_tex_15bit(i32 u, i32 v)
{
    uv_coords<inspect>(u, v);
    u32 addr = gts.base_addr + (v<<11) + (u<<1);
    u16 d = cR16(gts.VRAM, addr & 0xFFFFF);
    if constexpr (inspect) {
        if (dbg_attr) { dbg.smp.has = 0x80000000; dbg.smp.y = addr >> 11; dbg.smp.x = (addr >> 1) % 1024; dbg.smp.depth = 15; dbg.smp.val = d; dbg.smp.clut_sample = d; }
    }
    return d;
}

template<bool inspect>
void core::get_texture_sampler_from_texpage_and_palette(u32 texpage, u32 clut)
{
    u32 clx = (clut & 0x3F) << 4;
    u32 cly = (clut >> 6) & 0x1FF;

    u32 clut_addr = (cly * 2048) + (clx * 2);

    u32 tx_x = texpage & 15; // bits 0-3
    u32 tx_y = (texpage >> 4) & 1; // bit 4
    if constexpr (inspect) {
        if (dbg_attr) { dbg.smp.clut = (clut & 0xFFFF) | (texpage << 16); dbg.smp.clutaddr = clut_addr; }
    }
    gts.mk_new(tx_x, tx_y, clut_addr, this);
    gts.semi_mode = (texpage >> 5) & 3; // bit 5-6
    u32 tdepth = (texpage >> 7) & 3; // bit 7-8
    switch(tdepth) {
        case 0:
            gts.sample = &core::sample_tex_4bit<inspect>;
            break;
        case 1:
            gts.sample = &core::sample_tex_8bit<inspect>;
            break;
        case 2:
        case 3: // reserved; the GPU samples it as 15-bit direct
            gts.sample = &core::sample_tex_15bit<inspect>;
            break;
    }
}

void core::update_global_texpage(u32 texpage_in) {
    TEXPAGE = texpage_in;
    io.GPUSTAT.texture_page_x_base = (texpage_in & 15) << 3;
    io.GPUSTAT.texture_page_y_base = (texpage_in >> 4) & 1;
    io.GPUSTAT.semi_transparency = (texpage_in >> 5) & 3;
    io.GPUSTAT.texture_page_colors = (texpage_in >> 7) & 3;
}

template<bool inspect>
void core::parse_polygon(u32 cmd) {
#define GBIT(n) ((cmd >> n) & 1)
    parse.parse.goraud = GBIT(28);
    parse.num_verts = GBIT(27) ? 4 : 3;
    parse.parse.textured = GBIT(26) ? 1 : 0;
    parse.parse.semi_transparent = GBIT(25) ? 1 : 0;
    parse.parse.modulated = GBIT(24) ? 0 : 1;
#undef GBIT

    parse.draw.semi_transparent = parse.parse.semi_transparent;
    parse.draw.goraud = parse.parse.goraud;
    parse.draw.textured = parse.parse.textured;
    // IF textured AND goraud, !modulate, goraud=false
    // IF textured AND goraud, modulate, goraud=true
    // IF textured AND !goraud, modulate, goraud=false
    // IF textured AND !goraud, !modulate, goraud=false

    // IF !textured, goraud=goraud
    if (parse.parse.textured) {
        parse.draw.goraud &= parse.parse.modulated;
    }

    i32 a = parse.num_verts + 1; // vertices for each, plus first cmd
    if (parse.parse.goraud) a += parse.num_verts - 1;
    if (parse.parse.textured) a += parse.num_verts;

    parse.cmd_arg_num = a;
    parse.tri_func = tri_draw_funcs[inspect][parse.draw.semi_transparent << 3 | parse.draw.goraud << 2 | parse.draw.textured << 1 | io.GPUSTAT.dither];

    current_ins = &core::do_draw_polygon<inspect>;
}

template<bool inspect>
void core::parse_rectangle(u32 cmd) {
#define GBIT(n) ((cmd >> n) & 1)
    parse.parse.goraud = 0;
    parse.parse.textured = GBIT(26) ? 1 : 0;
    parse.parse.semi_transparent = GBIT(25) ? 1 : 0;
    parse.parse.modulated = GBIT(24) ? 0 : 1;
#undef GBIT

    i32 a = 2;
    u32 ss = (cmd >> 27) & 3;
    parse.draw.variable_size = 0;
    switch (ss) {
        case 0b00:
            // variable size!
            a++;
            parse.draw.variable_size = 1;
            break;
        case 0b01: // 1x1
            parse.draw.width = parse.draw.height = 1;
            break;
        case 0b10: // 8x8
            parse.draw.width = parse.draw.height = 8;
            break;
        case 0b11: // 16x16
            parse.draw.width = parse.draw.height = 16;
            break;
    }
    if (parse.parse.textured) a++;
    parse.cmd_arg_num = a;
    parse.parse.modulated &= parse.parse.textured;
    parse.rect_func = rect_draw_funcs[inspect][parse.parse.semi_transparent << 2 | parse.parse.textured << 1 | parse.parse.modulated];

    current_ins = &core::do_draw_rectangle<inspect>;
}

template<bool inspect>
void core::parse_line(u32 cmd) {
#define GBIT(n) ((cmd >> n) & 1)
    parse.parse.goraud = GBIT(28);
    parse.polyline_verts = GBIT(27);
    parse.parse.semi_transparent = GBIT(25);
#undef GBIT
    if (parse.polyline_verts) {
        parse.num_verts = 1;
        parse.cmd_arg_index = 1;
        parse.cmd_arg_num = 1;
        current_ins = &core::do_draw_line<inspect>;
    }
    else {
        parse.cmd_arg_num = 3 + parse.parse.goraud;
        current_ins = &core::do_draw_line<inspect>;
    }
    parse.line_func = line_draw_funcs[inspect][parse.parse.semi_transparent << 1 | parse.parse.goraud];
}

template<bool inspect>
void core::do_draw_line() {
    u32 color = CMD[0] & 0xFFFFFF;
    if constexpr (inspect) {
        if (dbg_attr) dbg.smp.first_color = color;
    }
    xy_from_cmd(V0, CMD[1]);
    V0.color24_from_cmd(CMD[0]);
    u32 a = 2;
    if (parse.parse.goraud)
        V1.color24_from_cmd(CMD[a++]);
    xy_from_cmd(V1, CMD[a]);

    (this->*parse.line_func)(&V0, &V1, color);
    if constexpr (inspect) {
        if (rec && !rec->empty()) {
            auto &r = rec->back(); r.nverts = 2; r.first_color = color;
            r.vx[0] = static_cast<i16>(V0.x); r.vy[0] = static_cast<i16>(V0.y); r.vx[1] = static_cast<i16>(V1.x); r.vy[1] = static_cast<i16>(V1.y);
        }
    }
}

template<bool inspect>
void core::do_draw_polygon() {
    // TODO: do it right! lol
    i32 idx = 0;
    u32 color = CMD[0] & 0xFFFFFF;
    if constexpr (inspect) {
        if (dbg_attr) dbg.smp.first_color = color;
    }
    RT_POINT2D*Vs[4] = {&V0, &V1, &V2, &V3};
    u32 texpage = 0, clut = 0;
    for (u32 i = 0; i < parse.num_verts; i++) {
        auto *v = Vs[i];
        if (i == 0 || parse.parse.goraud) {
            v->color24_from_cmd(CMD[idx++]);
        }
        xy_from_cmd(*v, CMD[idx++]);
        if (parse.parse.textured) {
            if (i == 0)
                clut = CMD[idx] >> 16;
            if (i == 1)
                texpage = CMD[idx] >> 16;
            v->uv_from_cmd(CMD[idx++]);
        }
    }
    assert(idx==parse.cmd_arg_num);
    if (parse.parse.textured) {
        update_global_texpage(texpage);
        get_texture_sampler_from_texpage_and_palette<inspect>(texpage, clut);
        if (!parse.parse.modulated) color = 0x808080;
    }
    (this->*parse.tri_func)(&V0, &V1, &V2, color);
    if (parse.num_verts == 4) {
        (this->*parse.tri_func)(&V1, &V2, &V3, color);
    }
    if constexpr (inspect) {
        if (rec && !rec->empty()) {
            auto &r = rec->back();
            r.nverts = parse.num_verts;
            r.first_color = CMD[0] & 0xFFFFFF;
            if (parse.parse.textured) { r.texpage = texpage; r.clut = clut; }
            RT_POINT2D *Vr[4] = {&V0, &V1, &V2, &V3};
            for (u32 i = 0; i < parse.num_verts && i < 4; i++) { r.vx[i] = static_cast<i16>(Vr[i]->x); r.vy[i] = static_cast<i16>(Vr[i]->y); }
        }
    }
}


template<bool inspect>
void core::cmd80_vram_copy()
{
    u32 src_y = CMD[1] >> 16;
    u32 src_x = CMD[1] & 0xFFFF;
    u32 dest_y = CMD[2] >> 16;
    u32 dest_x = CMD[2] & 0xFFFF;
    u32 height = CMD[3] >> 16;
    u32 width = CMD[3] & 0xFFFF;
#ifdef LOG_GP0
    printf("\nGP0 cmd80 copy from %d,%d to %d,%d size:%d,%d", src_x, src_y, dest_x,dest_y, width, height);
#endif

    if (inspect && inspect_skip()) return;
    for (u32 row = 0; row < height; row++) {
        for (u32 col = 0; col < width; col++) {
            u32 vram_x = (src_x + col) & 1023;
            u32 vram_y = (src_y + row) & 511;
            u32 vram_idx = (vram_y * 1024 + vram_x) * 2;
            u16 v = cR16(VRAM, vram_idx & 0xFFFFF);

            vram_x = (dest_x + col) & 1023;
            vram_y = (dest_y + row) & 511;
            vram_idx = (vram_y * 1024 + vram_x) * 2;

            if (io.GPUSTAT.preserve_masked_pixels) {
                u16 t = cR16(VRAM, vram_idx & 0xFFFFF);
                if (t & 0x8000) continue;
            }
            cW16(VRAM, vram_idx & 0xFFFFF, v | force_set_mask);
            if constexpr (inspect) set_cmd_px(vram_y, vram_x);
        }
    }

    //printf("\nCOPY VRAM %d,%d to %d,%d size:%d,%d");
}

template<bool inspect>
void core::do_draw_rectangle() {
    u32 color = CMD[0] & 0xFFFFFF;
    if constexpr (inspect) {
        if (dbg_attr) dbg.smp.first_color = color;
    }
    xy_from_cmd(V0, CMD[1]);
    u32 a = 2;
    i32 clut;
    if (parse.parse.textured) {
        V0.uv_from_cmd(CMD[a]);
        clut = CMD[a] >> 16;
        get_texture_sampler_from_texpage_and_palette<inspect>(TEXPAGE, clut);

        a++;
    }
    if (parse.draw.variable_size) {
        parse.draw.width = CMD[a] & 0xFFFF;
        parse.draw.height = CMD[a] >> 16;
    }

    V1.x = V0.x + parse.draw.width;
    V1.y = V0.y + parse.draw.height;

    (this->*parse.rect_func)(&V0, &V1, color);
    if constexpr (inspect) {
        if (rec && !rec->empty()) {
            auto &r = rec->back(); r.nverts = 4; r.first_color = CMD[0] & 0xFFFFFF;
            if (parse.parse.textured) { r.texpage = TEXPAGE; r.clut = static_cast<u32>(clut); }
            r.vx[0] = static_cast<i16>(V0.x); r.vy[0] = static_cast<i16>(V0.y); r.vx[1] = static_cast<i16>(V1.x); r.vy[1] = static_cast<i16>(V0.y);
            r.vx[2] = static_cast<i16>(V1.x); r.vy[2] = static_cast<i16>(V1.y); r.vx[3] = static_cast<i16>(V0.x); r.vy[3] = static_cast<i16>(V1.y);
        }
    }
}

void core::load_buffer_reset(u32 x, u32 y, u32 width, u32 height)
{
    load_buffer.x = x;
    load_buffer.y = y;
    load_buffer.width = width;
    load_buffer.height = height;
    load_buffer.line_ptr = (y * 2048) + x;
    load_buffer.img_x = load_buffer.img_y = 0;
}

void core::gp0_VRAM_to_CPU_continue() {
    u32 px = 0;
    for (u32 i = 0; i < 2; i++) {
        px >>= 16;
        u32 y = load_buffer.y+load_buffer.img_y;
        u32 x = load_buffer.x+load_buffer.img_x;
        u32 ay = y & 511;
        u32 ax = x & 1023;
        u32 addr = (2048*ay)+(ax*2);
        u16 v = cR16(VRAM, addr);
        px |= (static_cast<u32>(v) << 16);
        load_buffer.img_x++;
        if ((load_buffer.img_x) >= (load_buffer.width)) {
            load_buffer.img_x = 0;
            load_buffer.img_y++;
        }
    }
    io.GPUREAD = px;
    gp0_transfer_remaining--;
    if (gp0_transfer_remaining <= 0) {
        //printf("\nVRAM TO CPU: 0 TRANSFER REMAINING!");
        current_ins = nullptr;
        set_gp0_command_handler();
        VRAM_to_CPU_in_progress = false;
        ready_cmd();
    }
}

template<bool inspect>
void core::gp0_CPU_to_VRAM_continue(u32 cmd)
{
    if constexpr (inspect) {
        if (!is_replay && bus->gpu_cap.enabled) bus->gpu_cap.inflight.push_back(cmd);
    }
    for (u32 i = 0; i < 2; i++) {
        u32 px = cmd & 0xFFFF;
        cmd >>= 16;
        u32 y = load_buffer.y+load_buffer.img_y;
        u32 x = load_buffer.x+load_buffer.img_x;
        u32 ax = (x & 1023);
        u32 ay = (y & 511);;
        u32 addr = ((2048*ay)+(ax*2)) & 0xFFFFF;
        if (io.GPUSTAT.preserve_masked_pixels) {
            u16 v = cR16(VRAM, addr);
            if (v & 0x8000) continue;
        }
        cW16(VRAM, addr, px | force_set_mask);
        if constexpr (inspect) set_cmd_px(ay, ax);

        load_buffer.img_x++;
        if ((load_buffer.img_x) >= (load_buffer.width)) {
            load_buffer.img_x = 0;
            load_buffer.img_y++;
        }
    }
    gp0_transfer_remaining--;
    if (gp0_transfer_remaining <= 0) {
        //printf("\nCPU TO VRAM: 0 TRANSFER REMAINING!");
        current_ins = nullptr;
        handle_gp0 = &core::gp0_cmd<inspect>;
        ready_cmd();
        //unready_recv_dma();
    }
}

void core::gp0_VRAM_to_CPU_start() {
    unready_cmd();
    ready_vram_to_CPU();
    u32 x = CMD[1] & 1023;
    u32 y = (CMD[1] >> 16) & 511;
    u32 width = (((CMD[2] & 0xFFFF) - 1) & 0x3FF) + 1;
    u32 height = (((CMD[2] >> 16) - 1) & 0x1FF) + 1;
    //printf("\nVRAM TO CPU! %d,%d %dx%d", x, y, width, height);

    // Get imgsize, round it
    u32 imgsize = ((width * height) + 1) & 0xFFFFFFFE;
    //printf("\nVRAM->CPU IMGSIZE:%d  X:%d Y:%d WIDTH:%d HEIGHT:%d", imgsize, x, y, width, height);
    gp0_transfer_remaining = imgsize/2;
    if (gp0_transfer_remaining > 0) {
        VRAM_to_CPU_in_progress = true;
        load_buffer_reset(x, y, width, height);
        gp0_VRAM_to_CPU_continue();
    } else {
        printf("\nBad size image save: 0?");
        current_ins = nullptr;
        ready_cmd();
    }

}

template<bool inspect>
void core::gp0_CPU_to_VRAM_start()
{
    unready_cmd();
    ready_recv_dma();
    // Top-left corner in VRAM
    u32 x = CMD[1] & 1023;
    u32 y = (CMD[1] >> 16) & 511;

    // Resolution
    u32 width = (((CMD[2] & 0xFFFF) - 1) & 0x3FF) + 1;
    u32 height = (((CMD[2] >> 16) - 1) & 0x1FF) + 1;

    // Get imgsize, round it
    u32 imgsize = ((width * height) + 1) & 0xFFFFFFFE;
    //printf("\nCPU to VRAM! %d,%d %dx%d", x, y, width, height);;
    //printf("\nNEW CPU-VRAM TRANSFER x,y:%d,%d width,height:%d,%d  PC:%08x  CMD0:%08x CMD1:%08x CMD2:%08x", x, y, width, height, bus->cpu.regs.PC, CMD[0], CMD[1], CMD[2]);

    gp0_transfer_remaining = imgsize/2;
#ifdef LOG_GP0
    printf("\nTRANSFER IMGSIZE %d X:%d Y:%d WIDTH:%d HEIGHT:%d CMD:%08x", imgsize, x, y, width, height, CMD[0]);
#endif
    if (gp0_transfer_remaining > 0) {
        load_buffer_reset(x, y, width, height);
        handle_gp0 = &core::gp0_CPU_to_VRAM_continue<inspect>;
    } else {
        printf("\nBad size image load: 0?");
        current_ins = nullptr;
    }
}

void core::gp0_cmd_unhandled()
{

}

void core::new_frame() {
    io.frame ^= 1;
}

void core::write_gp0(u32 cmd) {
    (this->*handle_gp0)(cmd);
}

namespace {
// The handlers by number, as save states know them; each plain and for the inspector.
using command_func = void (core::*)();
}
std::array<u8, 2> core::command_kind() const {
    const command_func handlers[][2] = {{&core::do_draw_polygon<false>, &core::do_draw_polygon<true>},
        {&core::do_draw_rectangle<false>, &core::do_draw_rectangle<true>}, {&core::do_draw_line<false>, &core::do_draw_line<true>},
        {&core::cmd80_vram_copy<false>, &core::cmd80_vram_copy<true>}, {&core::gp0_VRAM_to_CPU_start, &core::gp0_VRAM_to_CPU_start},
        {&core::gp0_CPU_to_VRAM_start<false>, &core::gp0_CPU_to_VRAM_start<true>}, {&core::cmd02_quick_rect<false>, &core::cmd02_quick_rect<true>}};
    u8 kind = 0;
    for (u8 n = 0; n < std::size(handlers); ++n)
        if (current_ins && (current_ins == handlers[n][0] || current_ins == handlers[n][1])) kind = static_cast<u8>(n + 1);
    const bool continues = handle_gp0 == &core::gp0_CPU_to_VRAM_continue<false> || handle_gp0 == &core::gp0_CPU_to_VRAM_continue<true>;
    return {kind, static_cast<u8>(continues)};
}

void core::command_set(std::array<u8, 2> kind) {
    const bool in = inspect_mode;
    switch (kind[0]) {
        case 1:
            current_ins = in ? &core::do_draw_polygon<true> : &core::do_draw_polygon<false>;
            parse.tri_func = tri_draw_funcs[in][(parse.draw.semi_transparent & 1) << 3 | (parse.draw.goraud & 1) << 2 | (parse.draw.textured & 1) << 1 |
                                                io.GPUSTAT.dither];
            break;
        case 2:
            current_ins = in ? &core::do_draw_rectangle<true> : &core::do_draw_rectangle<false>;
            parse.rect_func = rect_draw_funcs[in][(parse.parse.semi_transparent & 1) << 2 | (parse.parse.textured & 1) << 1 | (parse.parse.modulated & 1)];
            break;
        case 3:
            current_ins = in ? &core::do_draw_line<true> : &core::do_draw_line<false>;
            parse.line_func = line_draw_funcs[in][(parse.parse.semi_transparent & 1) << 1 | (parse.parse.goraud & 1)];
            break;
        case 4: current_ins = in ? &core::cmd80_vram_copy<true> : &core::cmd80_vram_copy<false>; break;
        case 5: current_ins = &core::gp0_VRAM_to_CPU_start; break;
        case 6: current_ins = in ? &core::gp0_CPU_to_VRAM_start<true> : &core::gp0_CPU_to_VRAM_start<false>; break;
        case 7: current_ins = in ? &core::cmd02_quick_rect<true> : &core::cmd02_quick_rect<false>; break;
        default: current_ins = nullptr; break;
    }
    if (kind[1]) handle_gp0 = in ? &core::gp0_CPU_to_VRAM_continue<true> : &core::gp0_CPU_to_VRAM_continue<false>;
    else set_gp0_command_handler();
}

void core::set_gp0_command_handler()
{
    handle_gp0 = inspect_mode ? &core::gp0_cmd<true> : &core::gp0_cmd<false>;
}

template<bool inspect>
void core::gp0_cmd(u32 cmd) {
    if constexpr (inspect) {
        if (!is_replay && bus->gpu_cap.enabled) bus->gpu_cap.inflight.push_back(cmd);
    }
    if (VRAM_to_CPU_in_progress) {
        printf("\nWARN CMD DURING VRAM TO CPU!?");
    }
    if (parse.polyline_verts) {
        if ((cmd & 0xF000F000) == 0x50005000) {
            parse.polyline_verts = false;
            do_draw_polyline<inspect>();
            parse.cmd_arg_index = 0;
            current_ins = nullptr;
            return;
        }
        CMD[parse.cmd_arg_index++] = cmd;
        if (parse.cmd_arg_index > 122) {
            printf("\nWARN HUGE POLYLINE!");
        }
        return;
    }
    // Check if we have an instruction..
    if (current_ins) {
        CMD[parse.cmd_arg_index++] = cmd;
        assert(parse.cmd_arg_index<128);
        if (parse.cmd_arg_index == parse.cmd_arg_num) {
            // Execute instruction!
            (this->*current_ins)();
            current_ins = nullptr;
            parse.cmd_arg_index = 0;
        }
    } else {
        if constexpr (inspect) {
            if (rec) {
                cur_cmd_index = static_cast<u32>(rec->size());
                GP0_CMD_REC r{};
                r.word_off = replay_word_pos;
                r.cmd = cmd >> 24;
                u32 top3 = cmd >> 29;
                switch (top3) {
                    case 0b001: r.kind = GK_POLY; r.goraud = (cmd >> 28) & 1; r.textured = (cmd >> 26) & 1;
                                r.semi = (cmd >> 25) & 1; r.raw = (cmd >> 24) & 1; break;
                    case 0b010: r.kind = GK_LINE; r.goraud = (cmd >> 28) & 1; r.semi = (cmd >> 25) & 1; break;
                    case 0b011: r.kind = GK_RECT; r.textured = (cmd >> 26) & 1; r.semi = (cmd >> 25) & 1;
                                r.raw = (cmd >> 24) & 1; break;
                    case 0b100: r.kind = GK_COPY; break;
                    case 0b101: r.kind = GK_CPU2VRAM; break;
                    case 0b110: r.kind = GK_VRAM2CPU; break;
                    default: r.kind = ((cmd >> 24) == 0x02) ? GK_FILL : GK_OTHER; break;
                }
                rec->push_back(r);
            } else {
                cur_cmd_index++;
            }
        }
        CMD[0] = cmd;
        if constexpr (inspect) {
            if (dbg_attr) { dbg.smp.clut = 0; dbg.smp.has = 0; dbg.CMD = cmd >> 24; }
        }
        parse.cmd_arg_index = 1;
        parse.cmd_arg_num = 1;
        parse.polyline_verts = false;
        u32 cmdr = cmd >> 29;
        switch (cmdr) {
            case 0b001: // polygon
                parse_polygon<inspect>(cmd);
                return;
            case 0b010: // line
                parse_line<inspect>(cmd);
                return;
            case 0b011: // rectangle
                parse_rectangle<inspect>(cmd);
                return;
            case 0b100: // VRAM-to-VRAM
                current_ins = &core::cmd80_vram_copy<inspect>;
                parse.cmd_arg_num = 4;
                return;
            case 0b110: // VRAM-to-CPU
                current_ins = &core::gp0_VRAM_to_CPU_start;
                parse.cmd_arg_num = 3;
                return;
            case 0b101: // CPU-to-VRAM
                current_ins = &core::gp0_CPU_to_VRAM_start<inspect>;
                parse.cmd_arg_num = 3;
                return;
            default:
                break;
        }
        cmdr = cmd >> 24;
#ifdef LOG_GP0
        printf("\n(GPU) CMD %02x", cmdr);
#endif
        if ((cmdr >= 0x03) && (cmdr < 0x1F)) cmdr = 0;
        if constexpr (inspect) {
            if (dbg_attr) dbg.CMD = cmdr;
        }
        switch(cmdr) {
            case 0x00: // NOP
            case 0x01: // Clear cache (not implemented)
            case 0x03:
            case 0xE0:
            case 0xE7:
            case 0xE8:
            case 0xE9:
            case 0xEA:
            case 0xEB:
            case 0xEC:
            case 0xED:
            case 0xEE:
            case 0xEF:
                break;
            case 0x02: // Quick Rectangle
                //console.log('Quick rectangle!');
                current_ins = &core::cmd02_quick_rect<inspect>;
                parse.cmd_arg_num = 3;
                break;
                //case 0x21: // ??
                //    console.log('NOT IMPLEMENT 0x21');
                //    break;
            case 0x1F: // Set IRQ1
                io.GPUSTAT.irq1 = 1;
                if (!is_replay) {
                    printf("\nIRQ1 trigger");
                    bus->set_irq(IRQ_GPU, 1);
                }
                break;
            case 0xE1: // GP0 Draw Mode
#ifdef DBG_GP0
                printf("\nGP0 E1 set draw mode");
#endif
                //printf("\nSET DRAW MODE %08x", cmd);
                io.GPUSTAT.texture_page_x_base = cmd & 15;
                io.GPUSTAT.texture_page_y_base = (cmd >> 4) & 1;
                io.GPUSTAT.semi_transparency = (cmd >> 5) & 3;
                io.GPUSTAT.texture_page_colors = (cmd >> 7) & 3;
                io.GPUSTAT.dither = (cmd >> 9) & 1;
                io.GPUSTAT.drawing_to_display_area = (cmd >> 10) & 1;
                io.GPUSTAT.texture_page_y_base_2 = (cmd >> 1) & 1;
                TEXPAGE = cmd & 0xFFFF;
                rect.texture_x_flip = (cmd >> 12) & 1;
                rect.texture_y_flip = (cmd >> 13) & 1;
                break;
            case 0xE2: // Texture window
#ifdef DBG_GP0
                printf("\nGP0 E2 set draw mode");
#endif
                tx_win_x_mask = (cmd & 0x1F) << 3;
                tx_win_y_mask = ((cmd >> 5) & 0x1F) << 3;
                tx_win_x_offset = ((cmd >> 10) & 0x1F) << 3;
                tx_win_y_offset = ((cmd >> 15) & 0x1F) << 3;
                break;
            case 0xE3: // Set draw area upper-left corner
                draw_area_top = (cmd >> 10) & 0x1FF;
                draw_area_left = cmd & 0x3FF;
#ifdef DBG_GP0
                printf("\nGP0 E3 set draw area UL corner %d, %d", draw_area_top, draw_area_left);
#endif
                break;
            case 0xE4: // Draw area lower-right corner
                draw_area_bottom = ((cmd >> 10) & 0x1FF) + 1;
                draw_area_right = (cmd & 0x3FF) + 1;
#ifdef DBG_GP0
                printf("\nGP0 E4 set draw area LR corner %d, %d", draw_area_right, draw_area_bottom);
#endif
                break;
            case 0xE5: // Drawing offset
                draw_x_offset = mksigned11(cmd & 0x7FF);
                draw_y_offset = mksigned11((cmd >> 11) & 0x7FF);
#ifdef DBG_GP0
                printf("\nGP0 E5 set drawing offset %d, %d", draw_x_offset, draw_y_offset);
#endif
                break;
            case 0xE6: // Set Mask Bit setting
#ifdef DBG_GP0
                printf("\nGP0 E6 set bit mask");
#endif
                io.GPUSTAT.force_set_mask_bit = cmd & 1;
                force_set_mask = (cmd & 1) << 15;
                io.GPUSTAT.preserve_masked_pixels = (cmd >> 1) & 1;
                break;
            default:
                printf("\nUnknown GP0 command %08x", cmd);
                dbg_break("BAD GP0 CMD", 0);
                break;
        }
    }
}



void core::reset()
{
    ready_all();
    bus->dotclock_change();
}

template<bool inspect>
void core::do_draw_polyline() {
    u32 first_color = CMD[0] & 0xFFFFFF;
    if constexpr (inspect) {
        if (dbg_attr) dbg.smp.first_color = first_color;
    }
    // Go through all the args
    u32 num_points = parse.parse.goraud ? (parse.cmd_arg_index >> 1) : (parse.cmd_arg_index - 1);
    i32 idx = 0;
    V0.color24_from_cmd(CMD[idx++]);
    xy_from_cmd(V0, CMD[idx++]);
    while (idx < parse.cmd_arg_index) {
        if (parse.parse.goraud) V1.color24_from_cmd(CMD[idx++]);
        xy_from_cmd(V1, CMD[idx++]);
        (this->*parse.line_func)(&V0, &V1, first_color);
        V0.copyxycolor(V1);
    }
}

void core::recalc_display_area() {
// Get X1,Y1 - X2, Y2 of display area
    display_area.x1 = display_vram_x_start;
    display_area.y1 = display_vram_y_start;
    u32 full_width = (((display_horiz_end - display_horiz_start) / dotclock_divider) + 2) & ~3;
    u32 full_height = display_line_end - display_line_start;
    display_area.width = full_width;
    display_area.height = full_height;
    display_area.x2 = display_area.x1 + display_area.width;
    display_area.y2 = display_area.y1 + display_area.height;
    if (display_area.x2 > 1023) display_area.x2 = 1023;
    if (display_area.y2 > 511) display_area.y2 = 511;
    if (display_area.x1 > display_area.x2) display_area.x1 = display_area.x2;
    if (display_area.y1 > display_area.y2) display_area.y1 = display_area.y2;
    display_area.width = display_area.x2 - display_area.x1;
    display_area.height = display_area.y2 - display_area.y1;
    display_area.bits24 = io.GPUSTAT.display_area_24bit;

    display_area.draw_height = display_area.height * 2;
    display_area.draw_y2 = display_area.y1 + display_area.draw_height;

    //printf("\nDISPLAY AREA %d,%d to %d,%d (interlace:%d)", display_area.x1, display_area.y1, display_area.x2, display_area.y2, io.GPUSTAT.interlacing);
}

void core::write_gp1(u32 cmd)
{
    u32 cmdb = cmd >> 24;
    if ((cmdb >= 0x10) && (cmdb <= 0x1F)) cmdb = 0x10;
    switch(cmdb) {
        case 0:
            //printf("\nGP1 soft reset %08x", bus->cpu.gte.flags);
            // Soft reset
            io.GPUSTAT.texture_page_x_base = 0;
            io.GPUSTAT.texture_page_y_base = 0;
            io.GPUSTAT.semi_transparency = 0;
            io.GPUSTAT.texture_page_colors = 0;
            tx_win_x_mask = tx_win_y_mask = 0;
            tx_win_x_offset = tx_win_y_offset = 0;
            io.GPUSTAT.dither = 0;
            io.GPUSTAT.drawing_to_display_area = 0;
            io.GPUSTAT.texture_page_y_base_2 = 0;
            rect.texture_x_flip = rect.texture_y_flip = 0;
            draw_area_bottom = draw_area_right = draw_area_left = draw_area_top = 0;
            draw_x_offset = draw_y_offset = 0;
            io.GPUSTAT.force_set_mask_bit = 0;
            force_set_mask = 0;
            io.GPUSTAT.preserve_masked_pixels = 0;
            io.GPUSTAT.dma_dir = 0;
            io.GPUSTAT.display_disabled = 1;
            display_vram_x_start = display_vram_y_start = 0;
            io.GPUSTAT.hres1 = 0;
            io.GPUSTAT.hres2 = 0;
            io.GPUSTAT.video_mode_PAL = 0;
            io.GPUSTAT.interlacing = 1;
            display_horiz_start = 0x200;
            display_horiz_end = 0xC00;
            display_line_start = 0x10;
            display_line_end = 0x100;
            io.GPUSTAT.display_area_24bit = 0;
            set_gp0_command_handler();
            current_ins = nullptr;
            parse.cmd_arg_index = 0;
            //clear_FIFO();
            ready_cmd();
            ready_recv_dma();
            ready_vram_to_CPU();
            recalc_display_area();
            // TODO: remember to flush GPU texture cache
            break;
        case 0x01:
            set_gp0_command_handler();
            current_ins = nullptr;
            parse.cmd_arg_index = 0;
            gp0_transfer_remaining = 0;
            VRAM_to_CPU_in_progress = false;
            ready_cmd();
            ready_recv_dma();
            ready_vram_to_CPU();
            break;
        case 0x02:
            io.GPUSTAT.irq1 = 0;
            bus->set_irq(IRQ_GPU, 0);
            break;
        case 0x03: // DISPLAY DISABLE
            //TODO: do this
            break;
        case 0x04: // DMA direction
            io.GPUSTAT.dma_dir = cmd & 3;
            break;
        case 0x05: // VRAM start
            //console.log('GP1 VRAM start');
            display_vram_x_start = cmd & 0x3FF;
            display_vram_y_start = (cmd >> 10) & 0x1FF;
            recalc_display_area();
            if (!is_replay) bus->gpu_capture_on_flip(display_vram_x_start, display_vram_y_start);
            break;
        case 0x06: // Display horizontal range, in output coordinates
            display_horiz_start = cmd & 0xFFF;
            display_horiz_end = (cmd >> 12) & 0xFFF;
            bus->dotclock_change();
            recalc_display_area();
            break;
        case 0x07: // Display vertical range, in output coordinates
            display_line_start = cmd & 0x3FF;
            display_line_end = (cmd >> 10) & 0x3FF;
            recalc_display_area();
            break;
        case 0x08: {// Display mode
            //console.log('GP1 display mode');
            io.GPUSTAT.hres1 = cmd & 3;
            io.GPUSTAT.hres2 = ((cmd >> 6) & 1);

            io.GPUSTAT.vres = (cmd >> 2) & 1;
            io.GPUSTAT.video_mode_PAL = (cmd >> 3) & 1;
            io.GPUSTAT.display_area_24bit = (cmd >> 4) & 1;
            io.GPUSTAT.interlacing = (cmd >> 5) & 1;
            if ((cmd & 0x80) != 0) {
                printf("\nUnsupported display mode!");
            }
            bus->dotclock_change();
            recalc_display_area();
            break; }
        case 0x10: {
            // Read internal register
            u32 reg = cmd & 0xFFFFFF;
            reg &= 7;
            u32 r = 0;
            switch (reg) {
                case 0x00:
                case 0x01:
                case 0x06:
                case 0x07:
                    break;
                case 0x02:
                    r = (tx_win_x_mask >> 3);
                    r |= (tx_win_y_mask << 2);
                    r |= (tx_win_x_offset << 7);
                    r |= (tx_win_y_offset << 12);
                    io.GPUREAD = r;
                    break;
                case 0x03:
                    r = draw_area_top;
                    r |= (draw_area_left << 10);
                    io.GPUREAD = r;
                    break;
                case 0x04:
                    r = draw_area_bottom;
                    r |= (draw_area_right << 10);
                    io.GPUREAD = r;
                    break;
                case 0x05:
                    r = (draw_x_offset & 0x7FF);
                    r |= ((draw_y_offset & 0x7FF) << 11);
                    io.GPUREAD = r;
                    break;
                default: break;
            }
            break; }
        default:
            printf("\nUnknown GP1 command %08x", cmd);
            break;
    }
}

u32 core::read(u32 addr, u8 sz) {
    if (sz == 1) {
        return read(addr & ~3, 4) >> (8 * (addr & 3)) & 0xFF;
    }
    if (sz == 2) {
        return read(addr & ~3, 4) >> (8 * (addr & 3)) & 0xFFFF;
    }
    switch (addr) {
        case 0x1F801810: // GP0/GPUREAD
            return get_gpuread();
        case 0x1F801814: // GPUSTAT Read GPU Status Register
            return get_gpustat();
        default:
            NOGOHERE;
    }

}

void core::write(u32 addr, u8 sz, u32 val) {
    if (sz < 4) {
        write(addr & ~3, 4, val << (8 * (addr & 3)));
        return;
    }
    switch (addr) {
        case 0x1F801810: // GP0 Send GP0 Commands/Packets (Rendering and VRAM Access)
            write_gp0(val);
            return;
        case 0x1F801814: // GP1
            write_gp1(val);
            return;
        default:
            NOGOHERE;
    }
}

u32 core::get_gpuread()
{
    u32 v = io.GPUREAD;
    if (VRAM_to_CPU_in_progress) gp0_VRAM_to_CPU_continue();
    return v;
}

u32 core::get_gpustat()
{
    //printf("\nDMA_dir:%d", DMA_dir);
    switch(io.GPUSTAT.dma_dir) {
        case 0:
            io.GPUSTAT.dma_data_request_bit = 0;
            break;
        case 1:
            io.GPUSTAT.dma_data_request_bit = 1; // 0=full FIFO, 1 = not full
            break;
        case 2:
            io.GPUSTAT.dma_data_request_bit = io.GPUSTAT.ready_recv_dma;
            break;
        case 3:
            io.GPUSTAT.dma_data_request_bit = io.GPUSTAT.ready_vram_to_cpu;
            break;
        default:
            NOGOHERE;
    }
    // Bit 31 is the lowest bit of the VRAM row being displayed, counting from the display start Y (GP1(05h)).
    // In 240-line modes that is Y plus the displayed line, so it changes per scanline, and Y alone in vblank.
    // In 480-line interlace it is Y plus the field. Hardware reads Y alone in vblank there too, but this core
    // starts the display on the line after vblank, with no top border, and does not skip the displayed field's
    // rows when drawing; games that read the bit right after VSync (Ridge Racer Type 4) need the field kept.
    const CLOCK &clock = bus->clock;
    u32 row = display_vram_y_start;
    if (io.GPUSTAT.interlacing && io.GPUSTAT.vres) row += io.frame;
    else if (!clock.in_vblank)
        row += static_cast<u32>((bus->clock_current() - clock.frame_cycle_start) / clock.timing.scanline.cycles);
    io.GPUSTAT.interlaced_odd_frame = row & 1;
    return io.GPUSTAT.u;
}

const tri_draw_func core::tri_draw_funcs[2][16] = {
    {
        &core::draw_tri<false, false, false, false, false>,
        &core::draw_tri<false, false, false, true, false>,
        &core::draw_tri<false, false, true, false, false>,
        &core::draw_tri<false, false, true, true, false>,
        &core::draw_tri<false, true, false, false, false>,
        &core::draw_tri<false, true, false, true, false>,
        &core::draw_tri<false, true, true, false, false>,
        &core::draw_tri<false, true, true, true, false>,
        &core::draw_tri<true, false, false, false, false>,
        &core::draw_tri<true, false, false, true, false>,
        &core::draw_tri<true, false, true, false, false>,
        &core::draw_tri<true, false, true, true, false>,
        &core::draw_tri<true, true, false, false, false>,
        &core::draw_tri<true, true, false, true, false>,
        &core::draw_tri<true, true, true, false, false>,
        &core::draw_tri<true, true, true, true, false>,
    },
    {
        &core::draw_tri<false, false, false, false, true>,
        &core::draw_tri<false, false, false, true, true>,
        &core::draw_tri<false, false, true, false, true>,
        &core::draw_tri<false, false, true, true, true>,
        &core::draw_tri<false, true, false, false, true>,
        &core::draw_tri<false, true, false, true, true>,
        &core::draw_tri<false, true, true, false, true>,
        &core::draw_tri<false, true, true, true, true>,
        &core::draw_tri<true, false, false, false, true>,
        &core::draw_tri<true, false, false, true, true>,
        &core::draw_tri<true, false, true, false, true>,
        &core::draw_tri<true, false, true, true, true>,
        &core::draw_tri<true, true, false, false, true>,
        &core::draw_tri<true, true, false, true, true>,
        &core::draw_tri<true, true, true, false, true>,
        &core::draw_tri<true, true, true, true, true>,
    },
};

const rect_draw_func core::rect_draw_funcs[2][8] = {
    {
        &core::draw_rect<false, false, false, false>,
        &core::draw_rect<false, false, true, false>,
        &core::draw_rect<false, true, false, false>,
        &core::draw_rect<false, true, true, false>,
        &core::draw_rect<true, false, false, false>,
        &core::draw_rect<true, false, true, false>,
        &core::draw_rect<true, true, false, false>,
        &core::draw_rect<true, true, true, false>,
    },
    {
        &core::draw_rect<false, false, false, true>,
        &core::draw_rect<false, false, true, true>,
        &core::draw_rect<false, true, false, true>,
        &core::draw_rect<false, true, true, true>,
        &core::draw_rect<true, false, false, true>,
        &core::draw_rect<true, false, true, true>,
        &core::draw_rect<true, true, false, true>,
        &core::draw_rect<true, true, true, true>,
    },
};

const line_draw_func core::line_draw_funcs[2][4] = {
    {
        &core::draw_line<false, false, false>,
        &core::draw_line<false, true, false>,
        &core::draw_line<true, false, false>,
        &core::draw_line<true, true, false>,
    },
    {
        &core::draw_line<false, false, true>,
        &core::draw_line<false, true, true>,
        &core::draw_line<true, false, true>,
        &core::draw_line<true, true, true>,
    },
};

template<typename F, size_t N>
static void swap_variant(F &f, const F (&from)[N], const F (&to)[N])
{
    for (size_t i = 0; i < N; i++) {
        if (f == from[i]) {
            f = to[i];
            return;
        }
    }
}

void core::select_inspect(bool on)
{
    if (on == inspect_mode) return;
    inspect_mode = on;
    const u32 from = on ? 0 : 1, to = on ? 1 : 0;
    static constexpr void (core::*gp0_handlers[2][2])(u32) = {
        {&core::gp0_cmd<false>, &core::gp0_CPU_to_VRAM_continue<false>},
        {&core::gp0_cmd<true>, &core::gp0_CPU_to_VRAM_continue<true>},
    };
    static constexpr void (core::*commands[2][7])() = {
        {&core::do_draw_polygon<false>, &core::do_draw_rectangle<false>, &core::do_draw_line<false>,
         &core::do_draw_polyline<false>, &core::cmd80_vram_copy<false>, &core::gp0_CPU_to_VRAM_start<false>,
         &core::cmd02_quick_rect<false>},
        {&core::do_draw_polygon<true>, &core::do_draw_rectangle<true>, &core::do_draw_line<true>,
         &core::do_draw_polyline<true>, &core::cmd80_vram_copy<true>, &core::gp0_CPU_to_VRAM_start<true>,
         &core::cmd02_quick_rect<true>},
    };
    static constexpr texture_sample_func samplers[2][3] = {
        {&core::sample_tex_4bit<false>, &core::sample_tex_8bit<false>, &core::sample_tex_15bit<false>},
        {&core::sample_tex_4bit<true>, &core::sample_tex_8bit<true>, &core::sample_tex_15bit<true>},
    };
    swap_variant(handle_gp0, gp0_handlers[from], gp0_handlers[to]);
    swap_variant(current_ins, commands[from], commands[to]);
    swap_variant(gts.sample, samplers[from], samplers[to]);
    swap_variant(parse.tri_func, tri_draw_funcs[from], tri_draw_funcs[to]);
    swap_variant(parse.rect_func, rect_draw_funcs[from], rect_draw_funcs[to]);
    swap_variant(parse.line_func, line_draw_funcs[from], line_draw_funcs[to]);
}

}
