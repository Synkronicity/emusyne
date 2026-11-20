//
// Created by . on 11/25/25.
//
#include <cstring>
#include <cassert>
#include <cstdio>

#include "vic2.h"
#include "c64_bus.h"

#include "c64_vic2_color.h"

#include "helpers/enums.h"

namespace VIC2 {

core::core(C64::core *parent) : bus(parent) {
    for (u32 i = 0; i < 16; i++) {
        palette[i] = color::pepto::get_abgr(i, 1, 50.0f, 100.0f, 100.0f);
    }
    for (u32 i = 0; i < 8; i++) {
        sprites[i].num = i;
        sprites[i].bit = 1 << i;
    }
}

void core::update_IRQs() {
    io.IF.IRQ = (io.IF.u & io.IE.u & 15) != 0;
    bus->update_IRQ(1, io.IF.IRQ);
}

u8 core::read_IO(u16 addr, u8 old, bool has_effect) {
    addr &= 0x3F;
    switch (addr | 0xD000) {
        case 0xD000:
        case 0xD002:
        case 0xD004:
        case 0xD006:
        case 0xD008:
        case 0xD00A:
        case 0xD00C:
        case 0xD00E: {
            sprite &sp = sprites[addr >> 1];
            return sp.x & 0xFF;
        }
        case 0xD001:
        case 0xD003:
        case 0xD005:
        case 0xD007:
        case 0xD009:
        case 0xD00B:
        case 0xD00D:
        case 0xD00F: {
            sprite &sp = sprites[addr >> 1];
            return sp.y; }
        case 0xD010: return io.D010;
        case 0xD011: return (io.CR1.u & 0x7F) | ((raster_counter() & 0x100) >> 1);
        case 0xD012: return raster_counter();
        case 0xD013: return io.LPX;
        case 0xD014: return io.LPY;
        case 0xD015: return io.ME;
        case 0xD016: return io.CR2.u | 0xC0;
        case 0xD017: return io.MYE; // sprite expansion
        case 0xD018: return io.D018 | 1;
        case 0xD019: return io.IF.u | 0x70;
        case 0xD01A: return io.IE.u | 0xF0;
        case 0xD01B: return io.MDP;
        case 0xD01C: return io.MMC;
        case 0xD01D: return io.MXE;
        case 0xD01E: {
            u8 r = io.SSx;
            if (has_effect) io.SSx = 0;
            return r; }
        case 0xD01F: {
            u8 r = io.SDx;
            if (has_effect) io.SDx = 0;
            return r; }
        case 0xD020: return io.EC;
        case 0xD021: return io.BC[0];
        case 0xD022: return io.BC[1];
        case 0xD023: return io.BC[2];
        case 0xD024: return io.BC[3];
        case 0xD025: return io.MM[0];
        case 0xD026: return io.MM[1];
        case 0xD027: return io.MC[0];
        case 0xD028: return io.MC[1];
        case 0xD029: return io.MC[2];
        case 0xD02A: return io.MC[3];
        case 0xD02B: return io.MC[4];
        case 0xD02C: return io.MC[5];
        case 0xD02D: return io.MC[6];
        case 0xD02E: return io.MC[7];
    }
    return 0xFF;
}

void core::update_SSx(u8 val) {
    if ((io.SSx == 0) && (val > 0)) {
        io.IF.MMC = 1;
        update_IRQs();
    }
    io.SSx |= val;
}

void core::update_SDx(u8 val) {
    if ((io.SDx == 0) && (val > 0)) {
        io.IF.MBC = 1;
        update_IRQs();
    }
    io.SDx |= val;
}

void core::write_IO(u16 addr, u8 val) {
    addr &= 0x3F;
    switch (addr | 0xD000) {
        case 0xD000:
        case 0xD002:
        case 0xD004:
        case 0xD006:
        case 0xD008:
        case 0xD00A:
        case 0xD00C:
        case 0xD00E: {
            sprite &sp = sprites[addr >> 1];
            sp.x = (sp.x & 0x100) | val;
            return;
        }
        case 0xD001:
        case 0xD003:
        case 0xD005:
        case 0xD007:
        case 0xD009:
        case 0xD00B:
        case 0xD00D:
        case 0xD00F: {
            sprite &sp = sprites[addr >> 1];
            sp.y = val;
            return; }
        case 0xD010:
            sprites[0].x = (sprites[0].x & 0xFF) | ((val & 1) << 8);
            sprites[1].x = (sprites[1].x & 0xFF) | ((val & 2) << 7);
            sprites[2].x = (sprites[2].x & 0xFF) | ((val & 4) << 6);
            sprites[3].x = (sprites[3].x & 0xFF) | ((val & 8) << 5);
            sprites[4].x = (sprites[4].x & 0xFF) | ((val & 0x10) << 4);
            sprites[5].x = (sprites[5].x & 0xFF) | ((val & 0x20) << 3);
            sprites[6].x = (sprites[6].x & 0xFF) | ((val & 0x40) << 2);
            sprites[7].x = (sprites[7].x & 0xFF) | ((val & 0x80) << 1);
            io.D010 = val;
            return;
        case 0xD011: // control register 1
            io.CR1.u = val;
            if (io.CR1.RSEL) {
                timing.frame.first_line = 51;
                timing.frame.last_line = 251;
            }
            else {
                timing.frame.first_line = 55;
                timing.frame.last_line = 247;
            }
            update_raster_compare((io.raster_compare & 0xFF) | ((val & 0x80) << 1));
            update_IRQs();
            return;
        case 0xD012: // raster counter
            // TODO: set comparison line for raster interrupt
            update_raster_compare((io.raster_compare & 0x100) | val);
            update_IRQs();
            return;
        case 0xD013: // LPX
            return;
        case 0xD014: // LPY
            return;
        case 0xD015:
            io.ME = val;
            sprites[0].enabled = (val >> 0) & 1;
            sprites[1].enabled = (val >> 1) & 1;
            sprites[2].enabled = (val >> 2) & 1;
            sprites[3].enabled = (val >> 3) & 1;
            sprites[4].enabled = (val >> 4) & 1;
            sprites[5].enabled = (val >> 5) & 1;
            sprites[6].enabled = (val >> 6) & 1;
            sprites[7].enabled = (val >> 7) & 1;
            return;
        case 0xD016:
            io.CR2.u = val;
            if (io.CR2.CSEL) {
                timing.line.first_col = 24 + (14 * 8);
                timing.line.last_col = 344 + (14 * 8);
            }
            else {
                timing.line.first_col = 31 + (14 * 8);
                timing.line.last_col = 335 + (14 * 8);
            }
            return;
        case 0xD017:
            io.MYE = val;
            sprites[0].y_expand = (val >> 0) & 1;
            sprites[1].y_expand = (val >> 1) & 1;
            sprites[2].y_expand = (val >> 2) & 1;
            sprites[3].y_expand = (val >> 3) & 1;
            sprites[4].y_expand = (val >> 4) & 1;
            sprites[5].y_expand = (val >> 5) & 1;
            sprites[6].y_expand = (val >> 6) & 1;
            sprites[7].y_expand = (val >> 7) & 1;
            for (auto &sp : sprites) {
                if (!sp.y_expand) sp.y_expand_flipflop = 1;
            }
            return;
        case 0xD018:
            io.D018 = val;
            io.ptr.VM = (val & 0xF0) << 6;
            io.ptr.CB = (val & 0x0E) << 10;
            return;
        case 0xD019:
            io.IF.u &= ~(val & 15);
            update_IRQs();
            return;
        case 0xD01A:
            io.IE.u = val & 15;
            update_IRQs();
            return;
        case 0xD01B:
            io.MDP = val;
            return;
        case 0xD01C:
            io.MMC = val;
            sprites[0].multicolor = (val >> 0) & 1;
            sprites[1].multicolor = (val >> 1) & 1;
            sprites[2].multicolor = (val >> 2) & 1;
            sprites[3].multicolor = (val >> 3) & 1;
            sprites[4].multicolor = (val >> 4) & 1;
            sprites[5].multicolor = (val >> 5) & 1;
            sprites[6].multicolor = (val >> 6) & 1;
            sprites[7].multicolor = (val >> 7) & 1;
            return;
        case 0xD01D:
            io.MXE = val;
            sprites[0].x_expand = (val >> 0) & 1;
            sprites[1].x_expand = (val >> 1) & 1;
            sprites[2].x_expand = (val >> 2) & 1;
            sprites[3].x_expand = (val >> 3) & 1;
            sprites[4].x_expand = (val >> 4) & 1;
            sprites[5].x_expand = (val >> 5) & 1;
            sprites[6].x_expand = (val >> 6) & 1;
            sprites[7].x_expand = (val >> 7) & 1;
            return;
        case 0xD01E:
            return;
        case 0xD01F:
            return;
        case 0xD020: io.EC = val & 15; return;
        case 0xD021: io.BC[0] = val & 15; return;
        case 0xD022: io.BC[1] = val & 15; return;
        case 0xD023: io.BC[2] = val & 15; return;
        case 0xD024: io.BC[3] = val & 15; return;
        case 0xD025: io.MM[0] = val & 15; return;
        case 0xD026: io.MM[1] = val & 15; return;
        case 0xD027: io.MC[0] = val & 15; return;
        case 0xD028: io.MC[1] = val & 15; return;
        case 0xD029: io.MC[2] = val & 15; return;
        case 0xD02A: io.MC[3] = val & 15; return;
        case 0xD02B: io.MC[4] = val & 15; return;
        case 0xD02C: io.MC[5] = val & 15; return;
        case 0xD02D: io.MC[6] = val & 15; return;
        case 0xD02E: io.MC[7] = val & 15; return;
    }

}

void core::write_color_ram(u16 addr, u8 val) {
    addr &= 0x3FF;
    COLOR[addr] = val & 15;
}

u8 core::read_color_ram(u16 addr, u8 old, bool has_effect) {
    addr &= 0x3FF;
    return (open_bus & 0xF0) | COLOR[addr];
}

void core::reset() {
    io.IF.u = io.IE.u = 0;
    update_IRQs();
    ba_low_cycles = 0;
    signals = {};
    graphics_pipe[0] = graphics_pipe[1] = {};
    io.raster_compare_protect = false;
    hpos = 0;
    vpos = -1;
    new_frame();
}

void core::do_g_access() {
    // Address generator has 3 modes
    // BMM=0 character generator
    // BMM=1 bitmap access
    // if ECM is set, address lines 9 and 10 are held low
    u16 addr;
    if (io.CR1.BMM) {
        addr = (io.ptr.CB & 0x2000) | ((vc & 0x3FF) << 3) | rc;
    }
    else {
        addr = rc | ((mtx & 0xFF) << 3) | io.ptr.CB;
    }
    if (io.CR1.ECM) addr &= 0xF9FF;
    //if (vpos == 78) printf("\nG V:%d X:%d addr:%04x mtx:%02x", vpos, hpos, addr, mtx & 0xFF);
    g_access = open_bus = read_mem(read_mem_ptr, addr);
}

void core::mem_access() {
    u32 lcyc = hpos >> 3;
    g_access = 0;
    //assert(vc<1000);
    if ((lcyc >= 15) && (lcyc <= 54) && (state == displaying)) {
        if (vmli < 40) mtx = SCREEN_MTX[vmli];
        do_g_access();
        vmli++;
        vc++;
        vc &= 0x3FF;
    }
    else {
        g_access = 0;
        // Idle graphics fetches retain ECM's address mask. Other idle
        // slots always fetch $3fff; refresh occupies cycles 11 through 15.
        if (lcyc >= 10 && lcyc <= 14) {
            open_bus = read_mem(read_mem_ptr, 0x3F00 | refresh_counter--);
        }
        else {
            const bool graphics_slot = lcyc >= 15 && lcyc <= 54;
            open_bus = read_mem(read_mem_ptr, graphics_slot && io.CR1.ECM ? 0x39FF : 0x3FFF);
        }
    }
    //if (vpos == 78) printf("\nV:%d X:%d val:%03x", vpos, hpos, mtx);
    //if (vc == 50) mtx = SCREEN_MTX[vmli] | (10 << 8);
}

void core::reload_shifter() {
    u32 reverse = 0;
    //if (vpos == 78) printf("\nRELOAD SHIFTER %d %02x", hpos, g_access);
    for (u32 i = 0; i < 8; i++) {
        u8 bit = (g_access >> i) & 1;
        reverse |= bit << (7 - i);
    }
    /*if ((vpos == 78) && (hpos == 432)) {
        printf("\nFAKE RELOAD!");
        reverse = 0b11000011;
    }*/
    px_shifter |= reverse << shift_size;
    shift_size += 8;
    //assert(shift_size < 32);
    if (shift_size >= 33) {
        shift_size = 32;
    }
}

u8 core::get_color() {
    u8 out;
    u8 px;
    u8 mode = (io.CR1.ECM << 2) | (io.CR1.BMM << 1) | io.CR2.MCM;
    if (mode == 0) { // standard text
        px = px_shifter & 1;
        bg_collide = px;
        px_shifter >>= 1;
        shift_size = (shift_size > 0) ? shift_size - 1 : 0;
        out = px ? (mtx >> 8) : io.BC[0];
    }
    else if (mode == 1) { // multicolor text
        // How to interpret this depends on bit 11 of color data
        if (mtx & 0x800) { // MC flag=1 2-bit colors
            if (!(hpos & 1)) {
                px = ((px_shifter & 1) << 1) | ((px_shifter >> 1) & 1);
                bg_collide = px >= 2;
                if (px == 3) old_color = (mtx >> 8) & 7;
                else old_color = io.BC[px];
                px_shifter >>= 2;
                shift_size = (shift_size > 1) ? shift_size - 2 : 0;
            }
            out = old_color;
        }
        else { // MC flag=0
            px = px_shifter & 1;
            bg_collide = px;
            out = px ? ((mtx >> 8) & 7) : io.BC[0];
            px_shifter >>= 1;
            shift_size = (shift_size > 0) ? shift_size - 1 : 0;
        }
    }
    else if (mode == 2) { // standard bitmap
        px = px_shifter & 1;
        bg_collide = px;
        out = px ? ((mtx >> 4) & 15) : (mtx & 15);
        px_shifter >>= 1;
        shift_size = (shift_size > 0) ? shift_size - 1 : 0;
    }
    else if (mode == 3) { // multicolor bitmap
        if (!(hpos & 1)) {
            px = ((px_shifter & 1) << 1) | ((px_shifter >> 1) & 1);
            bg_collide = px >= 2;
            switch(px) {
                case 0: old_color = io.BC[0]; break;
                case 1: old_color = (mtx >> 4) & 15; break;
                case 2: old_color = mtx & 15; break;
                case 3: old_color = (mtx >> 8) & 15; break;
            }
            px_shifter >>= 2;
            shift_size = (shift_size > 1) ? shift_size - 2 : 0;
        }
        out = old_color;
    }
    else if (mode == 4) { // ECM text
        px = px_shifter & 1;
        bg_collide = px;
        out = px ? ((mtx >> 8) & 15) : io.BC[(mtx >> 6) & 3];
        px_shifter >>= 1;
        shift_size = (shift_size > 0) ? shift_size - 1 : 0;
    }
    else {
        bg_collide = 0;
        out = 0;
    }
    return out;
}

void core::shift_sprites() {
    for (auto &sp : sprites) {
        if (!(sprites_shifting & sp.bit)) {
            sp.shifter.color_latch = 0;
            continue;
        }
        if (!sp.displaying || (!sp.shifter.bits_left && !sp.shifter.pixel_hold)) {
            if (!sp.shifter.bits_left && !sp.shifter.pixel_hold) {
                sprites_shifting &= ~sp.bit;
            }
            sp.shifter.color_latch = 0;
            sp.shifter.pixel_hold = 0;
            continue;
        }
        if (sp.shifter.pixel_hold) {
            if (sp.fetch_halt) continue;
            sp.shifter.pixel_hold--;
            continue;
        }
        if (sp.fetch_halt) continue;
        if (sp.multicolor) {
            sp.shifter.color_latch = (sp.shifter.data >> 30) & 3;
            sp.shifter.bits_left -= 2;
            sp.shifter.data <<= 2;
        }
        else {
            sp.shifter.color_latch = (sp.shifter.data >> 31) & 1;
            sp.shifter.bits_left -= 1;
            sp.shifter.data <<= 1;
        }
        sp.shifter.pixel_hold = (sp.multicolor ? 2 : 1) * (sp.x_expand ? 2 : 1) - 1;
    }
}

void core::output_px() {
    bus->sample_light_pen_pixel();
    check_sprite_shifts();
    if (sprites_shifting != 0) {
        shift_sprites();
    }
    if (hpos == timing.line.first_col) hborder_on = false;
    if (hpos == timing.line.last_col) hborder_on = true;
    if (hpos>timing.line.pixels_per) {
        printf("\nUH OH NO TOO MANY PIXELS %d", hpos);
    }
    u8 bg_color = get_color();
    {
        u8 sprite_color = 0;
        u8 sprite_mask = 0;
        bool sprite_on = false;
        bool sprite_selected = false;
        for (auto &sp : sprites) {
            if (!sp.shifter.color_latch) continue;
            u8 c;
            if (sp.multicolor) {
                switch(sp.shifter.color_latch) {
                    case 1: c = io.MM[0]; break;
                    case 2: c = io.MC[sp.num]; break;
                    case 3: c = io.MM[1]; break;
                    default: c = 0; break;
                }
            }
            else {
                c = io.MC[sp.num];
            }
            sprite_mask |= sp.bit;
            // Sprite priority is resolved before foreground priority. A
            // hidden low-numbered sprite still masks higher-numbered ones.
            if (!sprite_selected) {
                sprite_selected = true;
                sprite_on = !(io.MDP & sp.bit) || !bg_collide;
                sprite_color = c;
            }
        }
        if (sprite_mask && bg_collide) update_SDx(sprite_mask);
        if (sprite_mask & (sprite_mask - 1)) update_SSx(sprite_mask);
        // The border covers the composed picture, not collision detection.
        line_output[hpos] = (vborder_on || hborder_on) ? io.EC : sprite_on ? sprite_color : bg_color;
        //line_output[hpos] = state == displaying ? 15 : 9;
        hpos++;
    }

}

void core::sprite_ptr_num(u8 num) {
    auto &sp = sprites[num];
    open_bus = read_mem(read_mem_ptr, io.ptr.VM | (1016 + num));
    sp.pointer = open_bus << 6;
}

u32 core::sprite_pointer_cycle(u8 num) const {
    // Zero-based: PAL 57,59,61,0,2,4,6,8; NTSC 58,60,62,64,1,3,5,7.
    const u32 first = timing.line.cycles_per == 63 ? 57 : 58;
    return (first + 2 * num) % timing.line.cycles_per;
}

u16 core::sprite_raster_x() const {
    const u32 cycle = ((hpos >> 3) + timing.line.cycles_per - 1) % timing.line.cycles_per;
    const bool ntsc = timing.line.cycles_per == 65;
    // The X counter skips the last group before zero on PAL and repeats $180 on NTSC.
    const u32 base = cycle < 13 ? (ntsc ? 408 : 400) + cycle * 8
        : (cycle - 13) * 8 - (ntsc && cycle >= 62 ? 8 : 0);
    return (base + (hpos & 7)) & 0x1ff;
}

void core::check_sprite_shifts() {
    const u32 cycle = ((hpos >> 3) + timing.line.cycles_per - 1) % timing.line.cycles_per;
    const u32 pixel = hpos & 7;
    const u16 x = sprite_raster_x();
    for (auto &sp : sprites) {
        const u32 pointer_cycle = sprite_pointer_cycle(sp.num);
        const u32 data_cycle = (pointer_cycle + 1) % timing.line.cycles_per;
        if (cycle == pointer_cycle && pixel == 3) sp.fetch_halt = true;
        if (cycle == data_cycle) {
            if (pixel == 2) {
                sprites_shifting &= ~sp.bit;
                sp.shifter.color_latch = 0;
            }
            if (pixel == 4) {
                sp.shifter.data = sp.fetched_data;
                sp.shifter.bits_left = 24;
                sp.shifter.pixel_hold = 0;
            }
            if (pixel == 7) sp.fetch_halt = false;
        }
        if (sp.displaying && !sp.fetch_halt && !(sprites_shifting & sp.bit)
            && x == sp.x_latched) {
            sprites_shifting |= sp.bit;
            sp.shifter.pixel_hold = 0;
        }
    }
}

void core::cycle() {

    // The CPU observes the new raster in cycle 1, not in the preceding line's final phi2.
    if (hpos >= timing.line.pixels_per) new_scanline();
    if (frame_start_pending && hpos == 8) {
        frame_start_pending = false;
        bus->light_pen_new_frame();
        do_raster_compare();
    }

    const graphics_sample output = graphics_pipe[0];
    graphics_pipe[0] = graphics_pipe[1];
    mem_access();
    graphics_pipe[1] = {static_cast<u8>(g_access), mtx};

    u32 lcyc = hpos >> 3;
    phi2_bus = 0xff;
    for (auto &sp : sprites) {
        const u32 pointer_cycle = sprite_pointer_cycle(sp.num);
        if (lcyc == pointer_cycle) sprite_ptr_num(sp.num);
        else if (lcyc == (pointer_cycle + 1) % timing.line.cycles_per) {
            if (sp.dma) {
                open_bus = read_mem(read_mem_ptr, sp.pointer | sp.mc);
                sp.mc = (sp.mc + 1) & 63;
            }
            sp.fetched_data = (sp.fetched_data & 0xff00ff00) | (open_bus << 16);
        }
    }
    // The matrix byte precedes its graphics fetch by one Phi2; the
    // graphics pixels and their color retire two clocks after that fetch.
    g_access = output.data;
    mtx = output.matrix;
    reload_shifter();
    for (u32 i = 0; i < 8; ++i) output_px();
    for (auto &sp : sprites) sp.x_latched = sp.x;
    update_bad_line();
    switch (lcyc) {
        case 13:
            vc = vcbase;
            vmli = 0;
            if (bad_line) rc = 0;
            break;
        case 15: update_sprite_mcbase(); break;
        case 57:
            if (rc == 7) {
                vcbase = vc;
                if (bad_line) {
                    state = displaying;
                }
                else {
                    state = idle;
                }
            }
            if (state == displaying) {
                rc = (rc + 1) & 7;
            }
            break;
    }

    const u32 dma_check = timing.line.cycles_per == 63 ? 54 : 55;
    if (lcyc == dma_check || lcyc == dma_check + 1) check_sprite_dma();
    if (lcyc == 55) update_sprite_expansion();
    if (lcyc == sprite_pointer_cycle(0)) update_sprite_display();
    update_bus_arbitration(lcyc);
    if (bad_line && lcyc >= 14 && lcyc <= 53) {
        assert(vmli < 40);
        const u8 data = signals.AEC ? read_mem(read_mem_ptr, vc | io.ptr.VM) : 0xff;
        SCREEN_MTX[vmli] = data | (COLOR[vc & 0x3ff] << 8);
    }
}

void core::update_bus_arbitration(u32 cycle) {
    bool request = bad_line && cycle >= 11 && cycle <= 53;
    for (const auto &sp : sprites) {
        // Three warning clocks, followed by the two sprite Phi2 slots.
        const u32 start = (sprite_pointer_cycle(sp.num) + timing.line.cycles_per - 3) % timing.line.cycles_per;
        const u32 offset = (cycle + timing.line.cycles_per - start) % timing.line.cycles_per;
        request |= sp.dma && offset < 5;
    }
    signals.BA = request;
    if (!request) ba_low_cycles = 0;
    else if (ba_low_cycles < 4) ++ba_low_cycles;
    signals.AEC = request && ba_low_cycles == 4;
}

void core::cycle_end() {
    const u32 cycle = (hpos >> 3) - 1;
    for (auto &sp : sprites) {
        const u32 pointer_cycle = sprite_pointer_cycle(sp.num);
        const bool first = cycle == pointer_cycle;
        const bool last = cycle == (pointer_cycle + 1) % timing.line.cycles_per;
        if (!first && !last) continue;
        u8 data = phi2_bus;
        if (sp.dma) {
            if (signals.AEC) data = read_mem(read_mem_ptr, sp.pointer | sp.mc);
            sp.mc = (sp.mc + 1) & 63;
        }
        const u32 shift = first ? 24 : 8;
        sp.fetched_data = (sp.fetched_data & ~(0xffu << shift)) | (static_cast<u32>(data) << shift);
    }
}

void core::new_frame() {
    master_frame++;
    //printf("\nNEW FRAME %lld", master_frame);
    vpos = 0;
    frame_start_pending = true;
    refresh_counter = 0xFF;
    vcbase = 0;
    state = idle;
    bad_line = false;
    io.latch.DEN = 0;
    if (bus->dbg.events.view.vec) {
        debugger_report_frame(bus->dbg.interface);
    }
    display->active_draw_buffer ^= 1;
    cur_output = static_cast<u8 *>(display->output[display->active_draw_buffer]);
    line_output = cur_output;
    memset(cur_output, 0, timing.frame.num_pixels);

    field ^= 1;
    //v->vpos = -1;

    //v->bus->scheduler.only_add_abs_w_tag(cur_clock + v->timing.line.cycles_per, 0, v, &new_frame, nullptr, 2);
}

void core::update_raster_compare(u16 val) {
    io.raster_compare = val;
    do_raster_compare();
}

void core::update_sprite_expansion() {
    for (auto & sp : sprites) {
        if (sp.dma && sp.y_expand) sp.y_expand_flipflop ^= 1;
    }
}

// PAL cycles 55/56; NTSC cycles 56/57.
void core::check_sprite_dma() {
    for (auto & sp: sprites) {
        if (!sp.enabled) continue;
        if (sp.y == (vpos & 0xFF) && !sp.dma) {
            sp.dma = true;
            sp.mcbase = 0;
            sp.y_expand_flipflop = 1;
        }
    }
}

void core::update_sprite_mcbase() {
    for (auto &sp : sprites) {
        if (sp.y_expand_flipflop) {
            sp.mcbase = sp.mc;
            if (sp.mcbase == 63) {
                sp.dma = false;
            }
        }
    }
}

void core::update_sprite_display() {
    for (auto &sp : sprites) {
        sp.mc = sp.mcbase;
        if (sp.dma && sp.enabled && (sp.y == (vpos & 0xFF))) {
            sp.displaying = true;
        }
        else if (!sp.dma) sp.displaying = false;
        sp.x_expand_flipflop = 1;
    }
}

void core::update_vpos(u16 val) {
    vpos = val;
    frame_start_pending = false;
    do_raster_compare();
    line_output = cur_output + (timing.line.pixels_per * vpos);
}

u16 core::raster_counter() const {
    // Unlike ordinary lines, raster zero begins at cycle 2.
    return frame_start_pending ? timing.frame.lines_per - 1 : vpos;
}

void core::do_raster_compare() {
    const bool match = io.raster_compare == raster_counter();
    if (!io.raster_compare_protect && match) {
        io.IF.RST = 1;
        update_IRQs();
    }
    io.raster_compare_protect = match;
}

void core::update_bad_line() {
    if ((vpos == 0x30) && io.CR1.DEN) {
        io.latch.DEN = 1;
    }
    bad_line = io.latch.DEN && (vpos >= 0x30) && (vpos <= 0xF7) && ((vpos & 7) == io.CR1.YSCROLL);
    if (bad_line) {
        state = displaying;
    }
}

void core::new_scanline() {
    //timing.scanline_start = cur_clock;
    hpos = 0;
    px_shifter = 0;
    shift_size = io.CR2.XSCROLL;
    if (vpos + 1 >= timing.frame.lines_per) new_frame();
    else update_vpos(vpos + 1);
    //printf("\nNEW SCANLINE %d", vpos);
    if ((vpos == timing.frame.first_line) && io.CR1.DEN) vborder_on = false;
    if (vpos == timing.frame.last_line) vborder_on = true;
    if (bus->dbg.events.view.vec) {
        debugger_report_line(bus->dbg.interface, vpos);
    }


}

void core::setup_timing() {
    //printf("\nDISPLAY STANDARD %d", bus->display_standard);
    switch (bus->display_standard) {
        case jsm::display_standards::NTSC: {
            printf("\nNTSC SETUP");
            timing.line.cycles_per = 65;
            timing.line.pixels_per = 520;
            timing.frame.lines_per = 263;
            timing.frame.cycles_per = timing.line.cycles_per * timing.frame.lines_per;
            timing.vblank.first_line = 13;
            timing.vblank.last_line = 40;
            // NTSC crystal 14.31818 MHz / 14 = 1,022,727.3 Hz CPU; / (65 x 263) ... ~59.826 Hz
            timing.second.frames_per = (14318180.0 / 14.0) / (65.0 * 263.0);
            //  pixels are 412-489-396;
            break;
        }
        case jsm::display_standards::PAL: {
            printf("\nPAL SETUP");
            timing.line.cycles_per = 63;
            timing.line.pixels_per = 504;
            timing.frame.lines_per = 312;
            timing.frame.cycles_per = timing.line.cycles_per * timing.frame.lines_per;
            timing.vblank.first_line = 300;
            timing.vblank.last_line = 15;
            // PAL crystal 17.734472 MHz / 18 = 985,248.4 Hz CPU; / (63 x 312) ... ~50.124 Hz
            timing.second.frames_per = (17734472.0 / 18.0) / (63.0 * 312.0);
            // pixels are 404-480-380
            break;
        default:
            printf("\nCRAP WRONG SETUP");
            assert(1==2);
            return;
        }
    }
    timing.frame.num_pixels = timing.frame.lines_per * timing.line.pixels_per;
    timing.frame.cycles_per = timing.line.cycles_per * timing.frame.lines_per;
    timing.second.cycles_per = static_cast<u32>(timing.frame.cycles_per * timing.second.frames_per);
}

}
