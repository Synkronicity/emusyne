/*
 * NOTE: parts of the DMA subsystem are almost directly from Ares.
 * I wanted to get it right and write a good article about it. Finding accurate
 *  info was VERY difficult, so I kept very close to the best source of
 *  info I could find - Ares
 */

#include <cstdlib>
#include <cassert>
#include <cstdio>
#include <cstring>

#include "helpers/debug.h"
#include "genesis_bus.h"
#include "genesis_vdp.h"
#include "genesis_debugger.h"
#include "mars/mars.h"

namespace genesis::VDP {

#define PLANE_A 0
#define PLANE_B 1
#define PLANE_WINDOW 2

#define SC_ARRAY_H32      0
#define SC_ARRAY_H40      1
#define SC_ARRAY_DISABLED 2 // H32 timing
#define SC_ARRAY_H40_VBLANK 3


//    UDS<<2 + LDS           neither   just LDS   just UDS    UDS+LDS
static constexpr u32 write_maskmem[4] = {0, 0xFF00, 0x00FF, 0};

struct slice {
    u8 pattern[16];
    u32 v, h;
    u32 plane;
};

void core::set_m68k_dtack()
{
    const bool stall = bus->io.m68k.VDP_FIFO_stall | bus->io.m68k.VDP_prefetch_stall;
    bus->io.m68k.stuck = stall;
    if (!stall) bus->m68k.pins.DTACK = 1;
}

#define WSWAP     if (addr & 1) v = (v & 0xFF00) | (val & 0xFF);\
                  else v = (v & 0xFF) | (val & 0xFF00);

u16 core::VRAM_read_byte(u16 addr) const {
    u16 val = VRAM_read(addr >> 1);
    u16 v = 0;
    WSWAP;
    return v;
}

template<bool do_debug>
void core::VRAM_write_byte(u16 addr, u16 val)
{
    u16 v = VRAM_read(addr >> 1);
    //if (dbg.traces.vdp4) DFT("\nVRAM writebyte_r %04x: %04x", addr, v);
    WSWAP;
    //if (dbg.traces.vdp4) DFT("\nVRAM writebyte %04x: %04x", addr, v);
    VRAM_write<do_debug>(addr >> 1, v);
}

u16 core::VSRAM_read(const u16 addr) const {
    return (addr > 39) ? 0 : VSRAM[addr];
}

template<bool do_debug>
void core::VSRAM_write(u16 addr, u16 val)
{
    if constexpr(do_debug) {
        DBG_EVENT(DBG_GEN_EVENT_WRITE_VSRAM);
    }
    if (addr < 40) VSRAM[addr] = val & 0x7FF;
}

template<bool do_debug>
void core::VSRAM_write_byte(const u16 addr, const u16 val)
{
    u16 v = VSRAM_read(addr >> 1);
    WSWAP;
    VSRAM_write<do_debug>(addr >> 1, v);
}

u16 core::CRAM_read(const u16 addr) const {
    return CRAM[addr & 0x3F];
}

template<bool do_debug>
void core::CRAM_write(const u16 addr, const u16 val)
{
    if constexpr(do_debug) {
        DBG_EVENT(DBG_GEN_EVENT_WRITE_CRAM);
    }
    CRAM[addr & 0x3F] = val & 0x1FF;
}

template<bool do_debug>
void core::CRAM_write_byte(u16 addr, const u16 val)
{
    addr = (addr & 0x7F);
    u16 v = CRAM_read(addr >> 1);
    WSWAP;
    CRAM_write<do_debug>(addr >> 1, v);
}

u32 core::fast_infer_slot() const
{
    const u64 elapsed = bus->clock.master_cycle_count - bus->clock.vdp.line_start;
    if (!latch.h40) return static_cast<u32>(elapsed / 20);
    constexpr u64 fast_slots = 200, fast_div = 16, slow_div = 20;
    if (elapsed < fast_slots * fast_div) return static_cast<u32>(elapsed / fast_div);
    return static_cast<u32>(fast_slots + (elapsed - fast_slots * fast_div) / slow_div);
}

bool core::fast_infer_hblank() const
{
    const u32 slot = fast_infer_slot();
    if (!latch.h40) return !(slot >= 6 && slot < 164);
    return !(slot >= 3 && slot < 197);
}

bool core::hblank_now() const
{
    return bus->fast_vdp ? fast_infer_hblank() : bus->clock.vdp.hblank_active != 0;
}

u16 core::read_counter() const
{
    if (io.counter_latch) return io.counter_latch_value;
    u16 vcnt = bus->clock.vdp.vcount;
    if (vcnt >= bus->clock.vdp.vcounter_jump_at) vcnt += bus->clock.vdp.vcounter_jump_add;
    vcnt &= 0x1FF;
    // Interlace (mode 1 or 3, not 2): bit 0 shows V8. Double-res shifts the count left one first.
    if (io.interlace_mode & 1) {
        if (io.interlace_mode & 2) vcnt <<= 1;
        vcnt = (vcnt & 0x3FE) | ((vcnt >> 8) & 1);
    }
    const u16 hcnt = bus->fast_vdp ? static_cast<u16>(fast_infer_slot() * 2)
                                   : bus->clock.vdp.hcount;
    return vcnt << 8 | hcnt;
}

// add is region-constant; the threshold moves with V30.
void core::update_vcounter_jump()
{
    if (bus->PAL) {
        bus->clock.vdp.vcounter_jump_add = 0xC7;
        bus->clock.vdp.vcounter_jump_at = io.cell30 ? 0x10B : 0x103;
    } else {
        bus->clock.vdp.vcounter_jump_add = 0xFA;
        bus->clock.vdp.vcounter_jump_at = io.cell30 ? 0x7FFF : 0xEB; // V30 on NTSC: no jump
    }
}

void core::init_slot_tables()
{
    // scanline h32
    // !HSYNC low
    //7X Sprite Tile Row (previous line)
    //68K Access Slot
    //Horizontal Scroll Data
    //4X Sprite Tile Row (previous line)
    //!HSYNC high
    // the hsync goes low in same place here...

#define SR(start,end,value) for (u32 i = (start); i < (end); i++) { s[i] = value; }
    enum slot_kinds *s = &slot_array[SC_ARRAY_H32][0];
    // still slow-clock here
    s[0] = slot_hscroll_data;
    SR(1,5,slot_sprite_pattern);
    // HSYNC HI here, and fast-clock
    s[5] = slot_layer_a_mapping;
    s[6] = slot_sprite_pattern;
    SR(7,9,slot_layer_a_pattern);
    s[9] = slot_layer_b_mapping;
    s[10] = slot_sprite_pattern;
    SR(12,14,slot_layer_b_pattern);

    u32 sn = 13;
    u32 first = 1;
    for (u32 j = 0; j < 5; j++) { // repeat 5 times
         for (u32 x = 0; x < 4; x++) { // repeat 4 times with minor change
#define S(x) s[sn] = x; sn++
             S(slot_layer_a_mapping);
             if (x == 3) { S(slot_refresh_cycle); }
             else { S(slot_external_access); }
             S(slot_layer_a_pattern);
             S(slot_layer_a_pattern);
             S(slot_layer_b_mapping);
             S(slot_sprite_mapping);
             S(slot_layer_b_pattern);
             if (first) {
                 first = 0;
                 S(slot_layer_b_pattern_first_trigger);
             }
             else {
                 S(slot_layer_b_pattern_trigger);
             }
        }
    }
    SR(141, 143, slot_external_access);
    SR(143, 156, slot_sprite_pattern);
    s[156] = slot_external_access;
    SR(157, 159, slot_sprite_pattern);
    SR(159, 164, slot_sprite_pattern);
    // HSYNC LOW
    SR(164, 170, slot_sprite_pattern);
    s[170] = slot_external_access;

    // Now do h40
    s = &slot_array[SC_ARRAY_H40][0];
    // slow-clock first 6 clocks
    s[0] = slot_hscroll_data;
    SR(1,5,slot_sprite_pattern);
    // now fast-clock
    s[5] = slot_layer_a_mapping;
    s[6] = slot_sprite_pattern;
    s[7] = s[8] = slot_layer_a_pattern;
    s[9] = slot_layer_b_mapping;
    s[10] = slot_sprite_pattern;
    s[11] = s[12] = slot_layer_b_pattern;
    // -1 fetch finish @ 12
    // then every 8 cycles @0 20 times
    // -1=12,
    // 0=20
    // 1=28
    // 2=36
    // 3=44
    // 4=52
    // 12 + (n+1)*8
    // so for n=19, sc 172 should be the last draw time
    // according to this we are 8 early


    // measured:
    // COL:0 MCLOCK:215 SC:13 H40:1
    // COL:19 MCLOCK:2648 SC:165 H40:1
    // HSYNC ON M:2635 SC:164 H40:1
    sn = 13;
    first = 1;
    for (u32 j = 0; j < 5; j++) {
        for (u32 x = 0; x < 4; x++) {
            S(slot_layer_a_mapping);
            if (x == 3) { S(slot_refresh_cycle); }
            else { S(slot_external_access); }
            S(slot_layer_a_pattern);
            S(slot_layer_a_pattern);
            S(slot_layer_b_mapping);
            S(slot_sprite_mapping);
            S(slot_layer_b_pattern);
            if (first) {
                S(slot_layer_b_pattern_first_trigger);
                first = 0;
            }
            else {
                S(slot_layer_b_pattern_trigger);
            }
        }
    }
    SR(173,175, slot_external_access);
    SR(175,197, slot_sprite_pattern); // 22
    // SLO CLOCK here
    s[197] = slot_sprite_pattern; // +1
    s[198] = slot_external_access;
    SR(199, 210, slot_sprite_pattern); // 199...209 = 11 slots

    // first 6 clocks slow.
    // next 191 fast
    // then starting at 197? slow again

    // Now do rendering disabled
    s = &slot_array[SC_ARRAY_DISABLED][0];
    //TODO: fill this
    // FOR NOW just put in 1 refersh slot every 16
    sn = 0;
    for (u32 i = 0; i < 171; i++) {
        if ((i & 7) == 0) { S(slot_refresh_cycle); }
        else { S(slot_external_access); }
    }

    // Now do vblank H40
    s = slot_array[SC_ARRAY_DISABLED+SC_ARRAY_H40];
    sn = 0;
    for (u32 i = 0; i < 211; i++) {
        if ((i & 7) == 0) { S(slot_refresh_cycle); }
        else { S(slot_external_access); }
    }
}
#undef S
#undef SR

template<bool do_debug>
void core::handle_iack(void* ptr)
{
    auto th = static_cast<core*>(ptr);
    switch(th->bus->m68k.state.internal_interrupt_level) {
        case 4:
            if (th->irq.vblank.pending && th->irq.vblank.enable) th->irq.vblank.pending = 0;
            else th->irq.hblank.pending = 0;
            break;
        case 6:
            if (th->irq.vblank.enable) th->irq.vblank.pending = 0;
            break;
        default:
            return;
    }
    th->bus->update_irqs<do_debug>();
}

core::core(genesis::core *bus_in) : bus(bus_in)
{
    term_out_ptr = &term_out[0];
    init_slot_tables();
    bus->m68k.register_iack_handler(static_cast<void *>(this), &core::handle_iack<false>, &core::handle_iack<true>);
}

void core::set_clock_divisor() const
{
    // first 200 SC slots in H40 are /4
    // the rest are /5
    bus->clock.vdp.clock_divisor = latch.h40 && (sc_slot <= 199) ? 16 : 20;
}

void core::latch_hcounter()
{
    irq.hblank.counter = irq.hblank.reload; // TODO: load this from register
}

template<bool do_debug>
void core::do_vcounter()
{
    if ((bus->clock.vdp.vcount >= 0) && (bus->clock.vdp.vcount <= (1+bus->clock.vdp.bottom_rendered_line))) {
        // Do down counter if we're not in line 0 or 224
        //printf("\nLN: %d COUNTER:%d", bus->clock.vdp.vcount, irq.hblank.counter);
        if (irq.hblank.counter == 0) {
            //printf("\nHBLANK @line %d", bus->clock.vdp.vcount);
            irq.hblank.pending = 1;
            latch_hcounter();
            if (bus->fast_vdp) bus->update_irqs<do_debug>();
            else irq.delay = latch.h40 ? 3 : 2;
        } else irq.hblank.counter--;
    }
}

void core::hblank(u32 new_value)
{
    bus->clock.vdp.hblank_active = new_value;
    set_clock_divisor();
}

void core::set_sc_array()
{
    if (((bus->clock.vdp.vblank_active) && (bus->clock.vdp.vcount != (bus->clock.timing.frame.scanlines_per-1))) || (!io.enable_display)) {
        sc_array = SC_ARRAY_DISABLED + latch.h40;
    }
    else sc_array = latch.h40;
}

template<bool do_debug>
void core::vblank(bool new_value)
{
    //bool old_value = bus->clock.vdp.vblank_active;
    bus->clock.vdp.vblank_active = new_value;
    io.vblank = new_value;

    if (new_value) {
        set_sc_array();
    }

    set_clock_divisor();
}

void core::new_frame(void* ptr, u64 key, u64 cur_clock, u32 jitter)
{
    u64 cur = cur_clock - jitter;
    auto *bus = static_cast<genesis::core *>(ptr);

    bus->clock.vdp.frame_start = cur;
    if (::dbg.do_debug) debugger_report_frame(bus->dbg.interface);
    bus->clock.master_frame++;

    //printf("\nNEW FRAME clk:%lld", bus->clock.master_cycle_count);
    bus->clock.vdp.vcount = -1;
    bus->clock.vdp.vblank_active = 0;
    if (bus->vdp.interlace_smooth && bus->vdp.io.interlace_mode == IM_double_res) bus->vdp.smooth_interlace_fields();
    bus->vdp.display->active_draw_buffer ^= 1;
    bus->clock.vdp.field = bus->vdp.display->active_draw_buffer;
    bus->clock.current_back_buffer = bus->vdp.display->active_draw_buffer;
    bus->clock.current_front_buffer = bus->vdp.display->active_draw_buffer ^ 1;
    bus->vdp.cur_output = static_cast<u16 *>(bus->vdp.display->output[bus->vdp.display->active_draw_buffer]);
    if (bus->vdp.io.interlace_mode == IM_double_res) {
        bus->vdp.display->cur_output_width = 1280;
        bus->vdp.display->cur_output_height = 2u * static_cast<u32>(bus->clock.vdp.bottom_rendered_line + 1);
    } else {
        bus->vdp.display->cur_output_width = 0;
        bus->vdp.display->cur_output_height = 0;
        memset(bus->vdp.cur_output, 0, 1280 * 240 * 2);
    }
    if (::dbg.do_debug) {
        for (u32 i = 0; i < 2; i++) {
            memset(bus->vdp.debug.px_displayed[bus->clock.current_back_buffer][i], 0, sizeof(debug.px_displayed[bus->clock.current_back_buffer][i]));
        }
    }

    bus->vdp.display->scan_y = 0;
    bus->vdp.display->scan_x = 0;
    //if (bus->clock.vdp.vcount == 0) {
    //printf("\nSCHEDULE NEXT FRAME FOR %lld", cur + bus->clock.timing.frame.cycles_per);
        bus->scheduler.only_add_abs_w_tag(cur + bus->clock.timing.frame.cycles_per, 0, bus, &new_frame, nullptr, 2);
    //}

    bus->vdp.set_clock_divisor();
}


// Runs once per field, after the field in the active buffer is complete. The present weaves the
// two field buffers; where the newest field changed since the last field of its parity, the older
// field's row is replaced with the newest field's row above it, so motion does not comb.
void core::smooth_interlace_fields()
{
    const u32 rows = static_cast<u32>(bus->clock.vdp.bottom_rendered_line) + 1;
    if (rows < 2 || rows > 240) return;
    constexpr u32 W = 1280;
    const u32 pa = display->active_draw_buffer & 1;
    const u16 *a = static_cast<const u16 *>(display->output[pa]);
    u16 *b = static_cast<u16 *>(display->output[pa ^ 1]);
    std::vector<u16> &hist = field_history[pa];
    if (hist.size() != W * 240) hist.assign(W * 240, 0xFFFF);

    for (u32 y = 0; y < rows; y++) {
        // Field 0 is on even output lines: B's row y lies between A's rows y-1 and y (A odd), or y and y+1 (A even).
        const u32 up = pa ? (y ? y - 1 : 0) : y;
        const u32 down = pa ? y : ((y + 1 < rows) ? y + 1 : y);
        const u16 *a_up = a + up * W, *a_down = a + down * W;
        const u16 *h_up = hist.data() + up * W, *h_down = hist.data() + down * W;
        u16 *b_row = b + y * W;
        for (u32 x = 0; x < W; x++) {
            if ((a_up[x] != h_up[x]) || (a_down[x] != h_down[x])) b_row[x] = a_up[x];
        }
    }
    memcpy(hist.data(), a, rows * W * sizeof(u16));
}

void core::print_scroll_info()
{
    printf("\nSCROLL AT LINE %d. HMODE:%d VMODE:%d", bus->clock.vdp.vcount, io.hscroll_mode, io.vscroll_mode);
    printf("\nHSCROLL A:%d VSCROLL A:%d", fetcher.hscroll[0], fetcher.vscroll_latch[0]);
    printf("\nFG WIDTH:%d  HEIGHT:%d", io.foreground_width, io.foreground_height);
}

void core::gen_z80_interrupt_off(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *bus = static_cast<genesis::core *>(ptr);
    bus->z80.notify_IRQ(false);
}

template void core::raise_vblank_irq<true>(void *, u64, u64, u32);
template void core::raise_vblank_irq<false>(void *, u64, u64, u32);

template<bool do_debug>
void core::raise_vblank_irq(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    th->irq.vblank.pending = 1;
    th->bus->update_irqs<do_debug>();
}

template<bool do_debug>
void core::new_scanline(u64 cur_clock)
{
    if (bus->fast_vdp) {
        line.sprite_mappings = latch.h40 ? 20u : 16u;
        line.sprite_patterns = latch.h40 ? 40u : 32u;
    }

    // We use info from last line to render this one, before we reset it!
    render_sprites();
    int old_vcount = bus->clock.vdp.vcount;
    bus->clock.vdp.vcount++;
    //printf("\nNEW SCANLINE %d old:%d clk:%lld", bus->clock.vdp.vcount, old_vcount, bus->clock.master_cycle_count);
    sc_slot = 0;
    set_clock_divisor();
    bus->clock.vdp.line_start = cur_clock;

    line.sprite_mappings = 0;
    line.sprite_patterns = 0;
    latch.h40 = io.h40;
    if constexpr(do_debug) {
        if (this->dbg.events.view.vec) {
            debugger_report_line(bus->dbg.interface, bus->clock.vdp.vcount);
        }
    }
    sprite_collision = sprite_overflow = 0;
    bus->clock.vdp.hcount = 0;
    display->scan_y++;
    display->scan_x = 0;
    cur_pixel = bus->clock.vdp.vcount * 1280;
    assert(cur_pixel < (1280u * static_cast<u32>(bus->clock.timing.frame.scanlines_per)));
    assert(bus->clock.vdp.vcount < bus->clock.timing.frame.scanlines_per);
    if (bus->clock.vdp.vcount < bus->clock.vdp.bottom_rendered_line) {
        line.screen_x = 0;

        // Set up the current row's fetcher...
        fetcher.column = 0;
        fetcher.hscroll[2] = 0; // Reset window
        memset(&ringbuf, 0, sizeof(ringbuf));

        u32 planes[2]{};
        get_line_hscroll(bus->clock.vdp.vcount, planes);

        u32 plane_wrap = (8 * io.foreground_width) - 1;

        for (u32 p = 0; p < 2; p++) {
            // Calculate fine X...
            fetcher.fine_x[p] = planes[p] & 15;

            // Unflip the hscroll value...
            fetcher.hscroll[p] = (0 - static_cast<i32>(planes[p])) & plane_wrap;
        }

        // DEBUG STUFF NOW
        if constexpr (do_debug) {
            auto *r = &debug.output_rows[bus->clock.vdp.vcount];
            r->h40 = io.h40;
            r->hscroll_mode = io.hscroll_mode;
            r->vscroll_mode = io.vscroll_mode;
            r->video_mode = io.mode5 ? 5 : 4;
            r->hscroll[0] = fetcher.hscroll[0];
            r->hscroll[1] = fetcher.hscroll[1];

            if (bus->clock.vdp.vcount == 0) {
                i32 col = -1;
                for (u32 i = 0; i < 21; i++) {
                    u32 vscrolls[2];
                    get_vscrolls(col++, vscrolls);
                    r->vscroll[0][i] = vscrolls[0];
                    r->vscroll[1][i] = vscrolls[1];
                }
            }
        }

        // So, fetches happen in 16-pixel (2-word) groups.
        // There's an extra 16-pixel fetch off the left side of the screen, for fine hscroll &15
    }

    line.screen_x = 0;
    line.screen_y = bus->clock.vdp.vcount;

    sc_slot = 0;
    fetcher.vscroll_latch[0] = VSRAM[0];
    fetcher.vscroll_latch[1] = VSRAM[1];

    if (bus->clock.vdp.vcount == 0) {
        vblank<do_debug>(false);
    }
    else if (bus->clock.vdp.vcount == bus->clock.vdp.vblank_on_line) {
        vblank<do_debug>(true);
        bus->z80_interrupt(1); // Z80 asserts vblank interrupt for 2573 mclocks
        bus->scheduler.only_add_abs(bus->clock.master_cycle_count + 2573, 0, bus, &gen_z80_interrupt_off, nullptr);
        if (bus->fast_vdp) {
            irq.vblank.pending = 1;
            bus->update_irqs<do_debug>();
        } else {
            i64 off = latch.h40 ? 768 : 800;
            bus->scheduler.only_add_abs(cur_clock + off, 0, this, &raise_vblank_irq<do_debug>, nullptr);
        }
    }
    //if (bus->clock.vdp.vcount == 0) latch_hcounter();
    if (bus->clock.vdp.vcount >= (bus->clock.vdp.bottom_rendered_line+2)) latch_hcounter(); // in vblank, continually reload. TODO: make dependent on vblank
    else do_vcounter<do_debug>();

    if (bus->mars) {
        if (old_vcount >= 0 && old_vcount < static_cast<i32>(bus->clock.vdp.bottom_rendered_line))
            bus->mars->vdp_composite_line(bus->vdp.cur_output + old_vcount * 1280, static_cast<u32>(old_vcount), bus->vdp.latch.h40);
        u32 vc = static_cast<u32>(bus->clock.vdp.vcount);
        if (vc < bus->clock.vdp.vblank_on_line)
            bus->mars->vdp_active_line(vc);
        else if (vc == bus->clock.vdp.vblank_on_line)
            bus->mars->vdp_enter_vblank();
        else
            bus->mars->vdp_vblank_line();
    }

    set_sc_array();

    if (bus->fast_vdp && !command.pending) {
        bus->clock.vdp.hblank_active = 0;
        const u64 render_off = latch.h40 ? 2760 : 2900;
        bus->scheduler.only_add_abs(cur_clock + render_off, 0, this, &render_line_event<do_debug>, nullptr);
    }
}


void core::schedule_scanline(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    u64 cur = clock - jitter;
    u64 next_scanline = cur + th->bus->clock.timing.scanline.cycles_per;
    th->bus->scheduler.only_add_abs_w_tag(next_scanline, 0, th, &schedule_scanline, nullptr, 1);
    if (::dbg.do_debug) th->new_scanline<true>(cur);
    else th->new_scanline<false>(cur);
}


void core::schedule_first()
{
    schedule_scanline(this, 0, 0, 0);
    //printf("\nFIRST NF FOR %d", bus->clock.timing.frame.cycles_per);
    bus->scheduler.only_add_abs_w_tag(bus->clock.timing.frame.cycles_per, 0, bus, &new_frame, nullptr, 2);
}

void core::restore_display_state()
{
    if (!display) return;
    display->active_draw_buffer &= 1;
    bus->clock.current_back_buffer = display->active_draw_buffer;
    bus->clock.current_front_buffer = display->active_draw_buffer ^ 1;
    cur_output = static_cast<u16 *>(display->output[bus->clock.current_back_buffer]);
}

void core::reschedule_from_state()
{
    restore_display_state();
    if (!display) return;

    const i32 scanlines_per0 = bus->clock.timing.frame.scanlines_per > 0 ? bus->clock.timing.frame.scanlines_per : 262;
    if ((bus->clock.vdp.vcount < -1) || (bus->clock.vdp.vcount >= scanlines_per0)) {
        bus->clock.vdp.vcount = -1;
    }
    if (bus->clock.vdp.bottom_rendered_line <= 0) {
        bus->clock.vdp.bottom_rendered_line = 223;
    }
    if (bus->clock.vdp.bottom_max_rendered_line < static_cast<u32>(bus->clock.vdp.bottom_rendered_line)) {
        bus->clock.vdp.bottom_max_rendered_line = static_cast<u32>(bus->clock.vdp.bottom_rendered_line);
    }
    bus->clock.vdp.vblank_on_line = bus->clock.vdp.bottom_rendered_line + 1;
    constexpr u32 frame_pixels = 1280 * 240;
    if (cur_pixel >= frame_pixels) {
        if ((bus->clock.vdp.vcount >= 0) && (bus->clock.vdp.vcount < 240)) {
            cur_pixel = static_cast<u32>(bus->clock.vdp.vcount) * 1280;
        }
        else {
            cur_pixel = 0;
        }
    }
    if (line.screen_x > 320) {
        line.screen_x = 0;
    }

    const i32 scanlines_per = bus->clock.timing.frame.scanlines_per > 0 ? bus->clock.timing.frame.scanlines_per : 262;
    const u64 now = bus->clock.master_cycle_count;
    const u64 scanline_cycles = bus->clock.timing.scanline.cycles_per ? bus->clock.timing.scanline.cycles_per : 3420;
    bus->scheduler.only_add_abs_w_tag(static_cast<i64>(now + scanline_cycles), 0, this, &schedule_scanline, nullptr, 1);

    const u64 frame_period = bus->clock.timing.frame.cycles_per
                                 ? bus->clock.timing.frame.cycles_per
                                 : (static_cast<u64>(scanlines_per) * scanline_cycles);
    u64 next_frame = bus->clock.vdp.frame_start + frame_period;
    while (next_frame <= now) next_frame += frame_period;
    bus->scheduler.only_add_abs_w_tag(static_cast<i64>(next_frame), 0, bus, &new_frame, nullptr, 2);
}

void core::register_scheduler_callbacks(scheduler_t &s)
{
    s.register_callback(bus, &new_frame, &new_frame, nullptr);
    s.register_callback(bus, &gen_z80_interrupt_off, &gen_z80_interrupt_off, nullptr);
    s.register_callback(this, &schedule_scanline, &schedule_scanline, nullptr);
    s.register_callback(this, &schedule_frame, &schedule_frame, nullptr);
    s.register_callback(this, &raise_vblank_irq<false>, &raise_vblank_irq<false>, nullptr);
    s.register_callback(this, &raise_vblank_irq<true>, &raise_vblank_irq<true>, nullptr);
    s.register_callback(this, &render_line_event<false>, &render_line_event<false>, nullptr);
    s.register_callback(this, &render_line_event<true>, &render_line_event<true>, nullptr);
}


bool core::fifo_empty() const
{
    return fifo.len == 0;
}

bool core::fifo_overfull() const
{
    return fifo.len > 4;
}

bool core::fifo_full() const
{
    return fifo.len > 3;
}

void core::fifo_push(u32 target, u32 address, u16 val)
{
    auto &slot = fifo.slots[(fifo.head + fifo.len) % 5];
    fifo.len++;
    slot.target = target;
    slot.addr = address;
    slot.val = val;
    slot.accesses = ((target == 3) || (target == 5)) ? 1 : 2;
}

template<bool do_debug>
void core::fifo_run_slot()
{
    auto &slot = fifo.slots[fifo.head];
    if (--slot.accesses) return;
    commit_data_write<do_debug>(slot.target, slot.addr, slot.val);
    fifo.head = (fifo.head + 1) % 5;
    fifo.len--;
    if (bus->io.m68k.VDP_FIFO_stall && !fifo_overfull()) {
        bus->io.m68k.VDP_FIFO_stall = 0;
        set_m68k_dtack();
    }
}

template<bool do_debug>
void core::fifo_force_drain_one()
{
    auto &slot = fifo.slots[fifo.head];
    commit_data_write<do_debug>(slot.target, slot.addr, slot.val);
    fifo.head = (fifo.head + 1) % 5;
    fifo.len--;
}

template<bool do_debug>
void core::commit_data_write(u32 target, u32 address, u16 val)
{
    u32 addr;
    switch (target) {
        case 1:
            addr = (address & 0x1FFFE) >> 1;
            if (address & 1) val = (val >> 8) | (val << 8);
            VRAM_write<do_debug>(addr, val);
            return;
        case 5:
            addr = (address >> 1) & 0x3F;
            addr = (addr % 40);
            VSRAM[addr] = val & 0x7FF;
            return;
        case 3: {
            addr = (address >> 1) & 0x3F;
            u32 v = (((val >> 1) & 7) << 0) | (((val >> 5) & 7) << 3) | (((val >> 9) & 7) << 6);
            CRAM_write<do_debug>(addr, v);
            return;
        }
        default:
            printf("\nUnknown data port write! Target:%d addr:%04x PC:%06x  cyc:%lld", target, address, bus->m68k.regs.PC, bus->clock.master_cycle_count);
            return;
    }
}

void core::recalc_window()
{
    if (io.window_RIGHT) {
        window.left_col = io.window_h_pos;
        window.right_col = latch.h40 ? 40 : 32;
    }
    else {
        window.left_col = 0;
        window.right_col = io.window_h_pos;
    }
    if (io.window_DOWN) {
        window.top_row = io.window_v_pos;
        window.bottom_row = 30;
    }
    else {
        window.top_row = 0;
        window.bottom_row = io.window_v_pos;
    }
    window.nt_base = io.window_table_addr;
    if (latch.h40)
        window.nt_base &= 0b111110; // Ignore lowest bit in h40
    window.nt_base <<= 10;
    //printf("\nWINDOW LEFT:%d RIGHT:%d TOP:%d BOTTOM:%d", window.left_col, window.right_col, window.top_row, window.bottom_row);
}


template void core::write_vdp_reg<true>(u16 rn, u16 val);
template void core::write_vdp_reg<false>(u16 rn, u16 val);

template<bool do_debug>
void core::write_vdp_reg(u16 rn, u16 val)
{
    val &= 0xFF;
    switch(rn) {
        case 0: // Mode Register 1
            io.blank_left_8_pixels = (val >> 5) & 1;
            irq.hblank.enable = (val >> 4) & 1;
            if ((!io.counter_latch) && (val & 2))
                io.counter_latch_value = read_counter();
            io.counter_latch = (val >> 1) & 1;
            io.enable_overlay = (val & 1) ^ 1;
            if (bus->fast_vdp) bus->update_irqs<do_debug>();
            else irq.delay = latch.h40 ? 3 : 2;
            // TODO: handle more bits
            return;
        case 1: // Mode regiser 2
            io.vram_mode = (val >> 7) & 1;
            io.enable_display = (val >> 6) & 1;
            irq.vblank.enable = (val >> 5) & 1;
            //printf("\nVBLANK ENABLE?%d", irq.vblank.enable);
            //if (irq.vblank.enable) printf("\nENABLE PC: %06x", this->m68k.regs.PC);
            dma.enable = (val >> 4) & 1;
            io.cell30 = (val >> 3) & 1;
            // TODO: handle more bits
            bus->clock.vdp.bottom_rendered_line = io.cell30 ? 239 : 223;
            bus->clock.vdp.vblank_on_line = bus->clock.vdp.bottom_rendered_line + 1;
            update_vcounter_jump();
            io.mode5 = (val >> 2) & 1;
            if (!io.mode5) printf("\nWARNING MODE5 DISABLED");

            if (bus->fast_vdp) bus->update_irqs<do_debug>();
            else irq.delay = latch.h40 ? 3 : 2;
            dma_run_if_ready<do_debug>();
            return;
        case 2: // Plane A table location
            io.plane_a_table_addr = (val & 0b01111000) << 9;
            return;
        case 3: // Window nametable location
            io.window_table_addr = (val & 0b111110) >> 1; // lowest bit ignored in H40 << 9
            recalc_window();
            return;
        case 4: // Plane B location
            io.plane_b_table_addr = (val & 15) << 12;
            return;
        case 5: // Sprite table location
            io.sprite_table_addr = (val & 0xFF) << 8;
            return;
        case 6: // um
            //io.sprite_generator_addr = (io.sprite_generator_addr & 0x7FFF) | (((val >> 5) & 1) << 15);
            return;
        case 7:
            io.bg_color = val & 63;
            return;
        case 8: // master system hscroll
            //printf("\nwrite SMS hscroll %d", val & 0xFF);
            return;
        case 9: // master system vscroll
            //printf("\nwrite SMS vscroll %d", val & 0xFF);
            return;
        case 10: // horizontal interrupt counter
            irq.hblank.reload = val;
            return;
        case 11: // Mode register 3
            io.enable_th_interrupts = (val >> 3) & 1;
            io.vscroll_mode = static_cast<vertical_scroll_modes>((val >> 2) & 1);
            io.hscroll_mode = static_cast<horizontal_scroll_modes>(val & 3);
            // TODO: do all of these
            return;
        case 12: // Mode register 4
            // TODO: handle more of these
            io.h40 = (val & 1) != 0;
            set_sc_array();
            set_clock_divisor();
            recalc_window();
            io.enable_shadow_highlight = (val >> 3) & 1;
            io.interlace_mode = static_cast<interlace_modes>((val >> 1) & 3);
            io.interlace_field = io.interlace_mode & 1; // status bit 4 exposes field only when interlacing
            return;
        case 13: // horizontal scroll data addr
            io.hscroll_addr = (val & 0x7F) << 9;
            return;
        case 14: // mostly unused
            return;
        case 15:
            command.increment = val & 0xFF;
            return;
        case 16: {
            u32 va = (val &3);
            switch(va) {
                case 0:
                    io.foreground_width = 32;
                    break;
                case 1:
                    io.foreground_width = 64;
                    break;
                case 2:
                    printf("\nWARNING BAD FOREGROUND WIDTH");
                    break;
                case 3:
                    io.foreground_width = 128;
                    break;
            }
            va = (val >> 4) & 3;
            switch(va) {
                case 0:
                    io.foreground_height = 32;
                    break;
                case 1:
                    io.foreground_height = 64;
                    break;
                case 2:
                    printf("\nWARNING BAD FOREGROUND HEIGHT");
                    break;
                case 3:
                    io.foreground_width = 128;
                    break;
            }
            io.foreground_width_mask = io.foreground_width - 1;
            io.foreground_height_mask = io.foreground_height - 1;
            io.foreground_width_mask_pixels = (io.foreground_width * 8) - 1;
            io.foreground_height_mask_pixels = (io.foreground_height * 8) - 1;

            // 64x128, 128x64, and 128x128 are invalid
            u32 total = io.foreground_width * io.foreground_height;
            if (total > 4096) {
                printf("\nWARNING INVALID FOREGROUND HEIGHT AND WIDTH COMBO");
            }
            return; }
        case 17: // window plane horizontal position
            io.window_h_pos = val & 0x1F;
            io.window_RIGHT = (val >> 7) & 1;
            recalc_window();
            return;
        case 18: // window plane vertical postions
            io.window_v_pos = (val & 0x1F);
            io.window_DOWN = (val >> 7) & 1;
            recalc_window();
            return;
        case 19:
            dma.len = (dma.len & 0xFF00) | (val & 0xFF);
            //printf("\nWR DMALEN(13) %04x %02x", dma.len, val);
            return;
        case 20:
            dma.len = (dma.len & 0xFF) | ((val << 8) & 0xFF00);
            //printf("\nWR DMALEN(14) %04x %02x", dma.len, val);
            return;
        case 21:
            // source be 22 bits
            dma.source_address = (dma.source_address & 0xFFFF00) | (val & 0xFF);
            //if (dbg.traces.vdp2) DFT("\nWR DMA ADDR(15) %06x", dma.source_address);
            return;
        case 22:
            dma.source_address = (dma.source_address & 0xFF00FF) | ((val << 8) & 0xFF00);
            //if (dbg.traces.vdp2) DFT("\nWR DMA ADDR(16) %06x", dma.source_address);
            return;
        case 23:
            dma.source_address = (dma.source_address & 0xFFFF) | (((val & 0x3F) << 16) & 0x7F0000);
            dma.mode = (val >> 6) & 3;
            dma.fill_pending = (val >> 7) & 1;
            //if (dbg.traces.vdp) printf("\nMODE! %d FILL PENDING! %d", dma.mode, dma.fill_pending);
            //if (dbg.traces.vdp2) DFT("\nWR DMA ADDR(17) %06x MODE:%d PEND:%d WAIT:%d", dma.source_address, dma.mode, command.pending, dma.fill_pending);
            dma_run_if_ready<do_debug>();
            return;
        case 29: // KGEN debug register, enable debugger
            dbg_break("KGEN debugger", bus->clock.master_cycle_count);
            break;

        case 30: // character for terminal out
            if constexpr(do_debug) {
                if (val == 0) {
                    *term_out_ptr = 0;
                    term_out_ptr = &term_out[0];
                    printf("[GEN CONSOLE] %s", term_out);
                    term_out[0] = 0;
                }
                else {
                    u64 sz = (term_out_ptr - (&term_out[0]));
                    if (sz > 16382) {
                        printf("\nGEN TERM OVERFLOW! FLUSHING!");
                        *term_out_ptr = 0;
                        term_out_ptr = &term_out[0];
                        printf("[GEN CONSOLE] %s", term_out);
                        term_out[0] = 0;
                    }
                    *term_out_ptr = val;
                    term_out_ptr++;
                }
            }
            break;
        default:
            printf("\nUNHANDLED VDP REG WRITE %02x: %02x", rn, val);
            break;
    }
}

void core::dma_source_inc()
{
    dma.source_address = (dma.source_address & 0xFFFF0000) | ((dma.source_address + 1) & 0xFFFF);
}

template<bool do_debug>
void core::dma_load()
{
    io.bus_locked = 1;
    if (fifo_full()) return;
    u32 addr = ((dma.mode & 1) << 23) | (dma.source_address << 1);
    u16 data = bus->mainbus_read<do_debug>(addr & 0xFFFFFF, 1, 1, 0, true);
    fifo_push(command.target, command.address, data);
    command.address = (command.address + command.increment) & 0x1FFFF;
    if constexpr(do_debug) {
        DBG_EVENT(DBG_GEN_EVENT_DMA_LOAD);
    }

    dma_source_inc();
    if (--dma.len == 0) {
        command.pending = 0;
        io.bus_locked = 0;
    }
    sc_skip = 1;
}

template<bool do_debug>
void core::dma_fill()
{
    if constexpr(do_debug) {
        DBG_EVENT(DBG_GEN_EVENT_DMA_FILL);
    }
    dma.active = 1;
    switch(command.target) {
        case 1:
            //printf("\nVDP DMA FILL VRAM ADDR:%04x DATA:%02x VBLANK:%d cyc:%lld", command.address, dma.fill_value, bus->clock.vdp.vblank_active, bus->clock.master_cycle_count);
            VRAM_write_byte<do_debug>(command.address, dma.fill_value);
            break;
        case 3:
            //if (dbg.traces.vdp2) DFT("\nVDP DMA FILL CRAM ADDR:%04x DATA:%02x", command.address, dma.fill_value);
            CRAM_write_byte<do_debug>(command.address, dma.fill_value);
            break;
        case 5:
            VSRAM_write_byte<do_debug>(command.address, dma.fill_value);
            break;
        default:
            //if (dbg.traces.vdp) printf("\nDMA FILL UNKNOWN!? target:%d value:%02x addr:%04x cyc:%lld", command.target, dma.fill_value, command.target, bus->clock.master_cycle_count);
            break;
    }
    //tracer.dma->notify({"fill(", hex(target, 1L), ":", hex(address, 5L), ", ", hex(data, 4L), ")"});

    dma_source_inc();
    command.address = (command.address + command.increment) & 0x1FFFF;
    if(--dma.len == 0) {
        command.pending = 0;
        dma.active = 0;
    }
}

template<bool do_debug>
void core::dma_copy()
{
    dma.active = 1;
    if constexpr(do_debug) {
        DBG_EVENT(DBG_GEN_EVENT_DMA_COPY);
    }

    u32 data = VRAM_read_byte(dma.source_address);
    //if (dbg.traces.vdp4) DFT("\nVDP DMA COPY VRAM SRC:%04x DEST:%04x DATA:%04x", (u32)dma.source_address, (u32)command.address, (u32)data);

    VRAM_write_byte<do_debug>(command.address, data);
    //tracer.dma->notify({"copy(", hex(source, 6L), ", ", hex(target, 1L), ":", hex(address, 5L), ", ", hex(data, 4L), ")"});

    dma_source_inc();
    command.address = (command.address + command.increment) & 0x1FFFF;
    if(--dma.len == 0) {
        command.pending = 0;
        dma.active = 0;
    }
}

template<bool do_debug>
void core::dma_run_if_ready()
{
    if (!dma.locked) {
        dma.locked = 1;
        if (dma.enable) {
            if (command.pending && !dma.fill_pending) { // Run once YO!
            //while(command.pending && !dma.fill_pending) {
                switch(dma.mode) {
                    case 0: case 1: dma_load<do_debug>(); break;
                    case 2: if (fifo_empty()) dma_fill<do_debug>(); break;
                    case 3: dma_copy<do_debug>(); break;
                }
            }
        }
        dma.locked = 0;
    }
}

template<bool do_debug>
void core::write_control_port(u16 val, u16 mask)
{
    if (command.latch == 1) { // Finish latching a DMA transfer command
        command.latch = 0;
        command.address = (command.address & 0b11111111111111) | ((val & 7) << 14);
        command.target = (command.target & 3) | ((val >> 4) & 3) << 2;
        //command.ready = ((val >> 6) & 1) | (command.target & 1);
        command.pending = ((val >> 7) & 1) & dma.enable;

        dma.fill_pending = dma.mode == 2; // Wait for fill
        if constexpr(do_debug) {
            if (command.pending && !dma.fill_pending) {
                switch(dma.mode) {
                    case 0:
                    case 1:
                        DBG_EVENT(DBG_GEN_EVENT_DMA_LOAD);
                        break;
                    case 2:
                        break;
                    case 3:
                        DBG_EVENT(DBG_GEN_EVENT_DMA_COPY);
                        break;
                }
            }
        }

        //if (dbg.traces.vdp2) DFT("\nSECOND WRITE. VAL:%04x ADDR:%06x DMA_ENABLE:%d TARGET:%d PENDING:%d WAIT:%d", val, command.address, dma.enable, command.target, command.pending, dma.fill_pending);
        dma_run_if_ready<do_debug>();
        return;
    }

    // command.address.bit(0,13) = data.bit(0,13);
    command.address = (command.address & 0b111100000000000000) | (val & 0b11111111111111);
    //   command.target.bit(0,1)   = data.bit(14,15);
    command.target = (command.target & 0b1100) | ((val >> 14) & 3);
    //printf("   SETTING TARGET TO %d", command.target);

    //printf("\nFIRST WRITE. VAL:%04x ADDR:%06x TARGET:%d PENDING:%d", val, command.address, command.target, command.pending);
    //  VAL:c000 ADDR:00c000
    /*if ((val == 0xc000) && (command.address == 0xc000) && (command.target == 3)) {
        printf("\nDID IT HERE AT CYCLE:%lld", bus->clock.master_cycle_count);
    }*/

    if (((val >> 14) & 3) != 2) { // It'll equal 2 if we're writing a register
        command.latch = 1;
        return;
    }

    write_vdp_reg<do_debug>((val >> 8) & 0x1F, val & 0xFF);
}

void core::schedule_frame(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    const u64 cur = clock - jitter;
    const u64 next_frame = cur + th->bus->clock.timing.frame.cycles_per;
    th->bus->scheduler.only_add_abs_w_tag(next_frame, 0, th, &schedule_frame, nullptr, 2);
}


u16 core::read_control_port(u16 old, bool has_effect)
{
    command.latch = 0;

    u16 v = bus->PAL;
    v |= command.pending << 1; // no DMA yet
    v |= hblank_now() << 2;
    v |= (bus->clock.vdp.vblank_active || (1 ^ io.enable_display)) << 3;
    v |= (bus->clock.vdp.field && io.interlace_field) << 4;
    v |= sprite_collision << 5;
    v |= sprite_overflow << 6;
    v |= irq.vblank.pending << 7;

    v |= fifo_full() << 8;
    v |= fifo_empty() << 9;

    // Open bus bits 10-15
    //v |= (old & 0xFC00);
    v |= 0b0011010000000000;

    if (has_effect && !io.mode5) {
        //assert(1==2);
        //io.vblank = 0;
        //genesis_m68k_vblank_irq(0);
        //printf("\nWHAT!?!");
    }
    //if (dbg.traces.vdp3) DFT("\nRD VDP CP DATA:%04x", v);
    return v;
}

u16 core::read_data_port(u16 old, u16 mask)
{
    command.latch = 0;
    command.ready = 0;
    u16 addr, data;
    switch(command.target) {
        case 0: // VRAM read
            addr = (command.address & 0x1FFFE) >> 1;
            data = VRAM_read(addr);
            command.address = (command.address + command.increment) & 0x1FFFF;
            return data;
        case 4: // VSRAM read
            addr = (command.address >> 1) & 63;
            data = VSRAM_read(addr);
            command.address = (command.address + command.increment) & 0x1FFFF;
            return data;
        case 8: // CRAM read
            addr = (command.address >> 1) & 0x3F;
            data = CRAM_read(addr);
            command.address = (command.address + command.increment) & 0x1FFFF;
            return ((data & 7) << 1) | (((data >> 3) & 7) << 5) | (((data >> 6) & 7) << 9);
    }

    //if (dbg.traces.vdp) printf("\nUnknown read port target %d", command.target);
    return 0;
}

template<bool do_debug>
void core::write_data_port(u16 val, bool is_cpu)
{
    //if (dbg.traces.vdp && is_cpu) dbg_printf("\nVDP data port write val:%04x is_cpu:%d target:%d", val, is_cpu, command.target);

    command.latch = 0;
    //if (dbg.traces.vdp) printf("\nWRITE VDP DATA PORT %04x cyc:%lld", val, bus->clock.master_cycle_count);

    if(dma.fill_pending) {
        dma.fill_pending = 0;
        dma.fill_value = val >> 8;
        if constexpr(do_debug) {
            DBG_EVENT(DBG_GEN_EVENT_DMA_FILL);
        }
    }

    if (!is_cpu || bus->fast_vdp) {
        commit_data_write<do_debug>(command.target, command.address, val);
        command.address = (command.address + command.increment) & 0x1FFFF;
        if (command.target == 1) dma_run_if_ready<do_debug>();
        return;
    }

    fifo_push(command.target, command.address, val);
    command.address = (command.address + command.increment) & 0x1FFFF;
    if (fifo_overfull()) {
        if (z80_writer) fifo_force_drain_one<do_debug>();
        else {
            bus->io.m68k.VDP_FIFO_stall = 1;
            set_m68k_dtack();
        }
    }
    if (command.target == 1) dma_run_if_ready<do_debug>();
}

u16 core::mainbus_read(u32 addr, u16 old, u16 mask, bool has_effect)
{
    /* 110. .000 .... .... 000m mmmm */
    if (((addr & 0b110000000000000000000000) ^ 0b001001110000000011100000) != 0b111001110000000011100000) {
        printf("\nERROR LOCK UP VDP!!!!");
        return 0;
    }

    addr = (addr & 0x1F) | 0xC00000;

    switch(addr) {
        case 0xC00000: // VDP data port
        case 0xC00002: // VDP data port
            if (has_effect) while (!fifo_empty()) fifo_force_drain_one<false>();
            return read_data_port(old, mask) & mask;
        case 0xC00004: // VDP control
        case 0xC00006: // VDP control
            return read_control_port(old, has_effect) & mask;
        case 0xC00008:
        case 0xC0000A:
        case 0xC0000C:
        case 0xC0000E:
            return read_counter() & mask;
    }

    return old;
}

u8 core::z80_read(u32 addr, u8 old, bool has_effect)
{
    if ((addr >= 0x7F00) && (addr < 0x7F20)) {
        return mainbus_read((addr & 0x1E) | 0xC00000, old, 0xFF, has_effect) & 0xFF;
    }
    return 0xFF;
}
template void core::z80_write<true>(u32 addr, u8 val);
template void core::z80_write<false>(u32 addr, u8 val);
template<bool do_debug>
void core::z80_write(u32 addr, u8 val)
{
    if ((addr >= 0x7F00) && (addr < 0x7F20)) {
        z80_writer = true;
        mainbus_write<do_debug>((addr & 0x1E) | 0xC00000, val, 0xFF);
        z80_writer = false;
    }
}

template void core::mainbus_write<true>(u32 addr, u16 val, u16 mask);
template void core::mainbus_write<false>(u32 addr, u16 val, u16 mask);

template<bool do_debug>
void core::mainbus_write(u32 addr, u16 val, u16 mask)
{
    if (((addr & 0b110000000000000000000000) ^ 0b001001110000000011100000) != 0b111001110000000011100000) {
        printf("\nERROR LOCK UP VDP!!!!");
        return;
    }

    // Duplicate!
    if (mask == 0xFF) {
        val = (val & 0xFF) | (val << 8);
    }
    else if (mask == 0xFF00) {
        val = (val & 0xFF00) | (val >> 8);
    }

    addr = (addr & 0x1F) | 0xC00000;
    switch(addr) {
        case 0xC00000: // VDP data port
        case 0xC00002:
            write_data_port<do_debug>(val, true);
            return;
        case 0xC00004: // VDP control
        case 0xC00006:
            write_control_port<do_debug>(val, mask);
            return;
        case 0xC00008: // H/V READ ONLY
        case 0xC0000A:
        case 0xC0000C:
        case 0xC0000E:
            return;
        case 0xC00010: // SN76489 write
        case 0xC00012:
        case 0xC00014:
        case 0xC00016:
            if ((mask & 0xFF) == 0) return; // Byte writes to wrong address have no effect
            bus->psg.write_data(val & 0xFF);
            return;
        case 0xC00018:
        case 0xC0001A:
            printf("\nDEBUG REG ADDR WRITE!");
            return;
        case 0xC0001C: // debug reg
        case 0xC0001E:
            printf("\nDEBUG REG WRITE!");
            return;
    }
    printf("\nBAD VDP WRITE addr:%06x val:%04x cycle:%lld", addr, val, bus->clock.master_cycle_count);
    bus->test_dbg_break("vdp_mainbus_write");
}

void core::reset()
{
    io.h40 = true; // H40 mode to start
    bus->clock.vdp.hblank_active = bus->clock.vdp.vblank_active = 0;
    bus->clock.vdp.hcount = 0;
    bus->clock.vdp.vcount = -1;
    cur_output = static_cast<u16 *>(display->output[display->active_draw_buffer]);
    bus->clock.current_back_buffer = display->active_draw_buffer;
    bus->clock.current_front_buffer = display->active_draw_buffer ^ 1;
    io.enable_display = 0;
    display->scan_x = display->scan_y = 0;
    update_vcounter_jump();
    set_clock_divisor();
}

void core::get_line_hscroll(u32 line_num, u32 *planes)
{
    u32 addr = io.hscroll_addr;
    switch(io.hscroll_mode) {
        case 0: // full-screen
            break;
        case 1: // invalid!
            printf("\nWARN INVALID HSCROLL MODE 1");
            return;
        case 2: // 8-pixel rows
            line_num >>= 3; // We only care about every 8 lines
            addr += line_num << 4; // Every 16 words
            break;
        case 3: // per-line scrolls
            addr += line_num << 1;
            break;
    }
    // - 1 & 1023 ^ 1023 should convert from negative to positive here. 0 = FFFF = 0 for instance. 1 = 0 = FFFF.
    planes[PLANE_A] = VRAM_read(addr);
    planes[PLANE_B] = VRAM_read(addr + 1);
}

void core::get_vscrolls(int column, u32 *planes)
{
    if (io.vscroll_mode == 0) {
        //planes[0] = VSRAM[0];
        //planes[1] = VSRAM[1];
        planes[0] = fetcher.vscroll_latch[0];
        planes[1] = fetcher.vscroll_latch[1];
        return;
    }
    if (column == -1) { // TODO: correctly simulate this
        if (latch.h40) {
            u32 v = VSRAM[19] & VSRAM[39];
            planes[0] = v;
            planes[1] = v;
            return;
        }
        else {
            planes[0] = 0;
            planes[1] = 0;
            return;
        }
    }
    //u32 col = (u32)column << 1;
    u32 col = static_cast<u32>(column) << 1;
    //assert(col<21);
    planes[0] = VSRAM[col];
    planes[1] = VSRAM[col+1];
}

static int fetch_order[4] = { 1, 0, 3, 2 };

void core::render_to_ringbuffer(u32 plane, slice *slice, u32 pattern_pos, u32 pattern_max)
{
    const u32 epos = pattern_max + 1;
    u32 *tail = &ringbuf[plane].tail;
    i32 *num = &ringbuf[plane].num;
    while(pattern_pos < epos) {
        auto *b = &ringbuf[plane].buf[*tail];
        const u32 c = slice->pattern[pattern_pos] & 63;
        const u32 priority = (slice->pattern[pattern_pos] >> 7) & 1;
        b->bg_table_y = slice->v;
        b->bg_table_x = slice->h + pattern_pos;
        if (c != 0) {
            b->has = 1;
            b->color = c;
        } else {
            b->has = 0;
            b->color = 0;
        }
        b->priority = priority;
        pattern_pos++;
        *tail = (*tail + 1) & 31;
        (*num)++;
    }
}


u32 core::window_transitions_off() const
{
    u32 row = bus->clock.vdp.vcount >> 3;
    if ((row >= window.top_row) && (row < window.bottom_row)) return 0;
    if (io.window_RIGHT) return 0; // Window only transitions OFF if left-to-middle
    if (window.right_col == 0) return 0; // Window doesn't transition OFF if hpos == 0
    int col = fetcher.column;

    return window.right_col == static_cast<u32>(col);
}
u32 core::window_transitions_on() const
{
    const u32 row = bus->clock.vdp.vcount >> 3;
    if ((row >= window.top_row) && (row < window.bottom_row)) return 0;
    if (!io.window_RIGHT) return 0; // Window only transitions OFF if left-to-middle
    if (window.left_col == 0) return 0; // Window doesn't transition ON if hpos == 0
    const int col = fetcher.column;
    return window.left_col == static_cast<u32>(col);
}


bool core::in_window() const
{
    u32 col = fetcher.column;
    u32 row = bus->clock.vdp.vcount >> 3;
    return (((col >= window.left_col) && (col < window.right_col)) ||
            ((row >= window.top_row) && (row < window.bottom_row)));
}

void core::fetch_slice(u32 nt_base_addr, u32 col, u32 vscroll, slice *slice, u32 plane_num)
{
    // IM3: tiles are 8x16 (64 bytes, 10-bit index), the line number doubles with the field as LSB,
    // and the 11-bit vscroll counts in those doubled lines.
    const u32 il = (io.interlace_mode == IM_double_res) ? 1u : 0u;
    const u32 fine_mask = 7u + (il << 3);
    const u32 tile_index_mask = il ? 0x3FFu : 0x7FFu;
    const u32 line_y = il ? ((static_cast<u32>(bus->clock.vdp.vcount) << 1) | (bus->clock.vdp.field & 1u))
                          : static_cast<u32>(bus->clock.vdp.vcount);
    const u32 vrow = line_y + vscroll;
    u32 tile_row = (vrow >> (3 + il)) & io.foreground_height_mask;
    u32 tile_col = (col >> 3) & io.foreground_width_mask;
    u32 fine_row = vrow & fine_mask;
    u32 foreground_width = io.foreground_width;
    if ((plane_num == 0) && in_window()) {
        // Replace with a window fetch!
        slice->plane = 2;
        nt_base_addr = window.nt_base;
        const u32 wy = line_y;
        tile_row = wy >> (3 + il);
        tile_col = fetcher.column << 1;
        fine_row = wy & fine_mask;
        foreground_width = latch.h40 ? 64 : 32;
    }
    else slice->plane = plane_num;
    slice->v = (vrow >> il) & io.foreground_height_mask_pixels;
    slice->h = (tile_col << 3) & io.foreground_width_mask_pixels;
    const u32 foreground_width_mask = foreground_width - 1;
    u32 tile_data = VRAM_read(nt_base_addr + (tile_row * foreground_width) + tile_col);
    u32 vflip = (tile_data >> 12) & 1;
    u32 tile_addr = (tile_data & tile_index_mask) << (5 + il);
    tile_addr += (vflip ? (fine_mask - fine_row) : fine_row) << 2;

    const u8 *ptr = reinterpret_cast<u8 *>(VRAM) + tile_addr;
    u32 pattern_idex = 0;
    u32 hflip = (tile_data >> 11) & 1;
    u32 palette = ((tile_data >> 13) & 3) << 4;
    u32 priority = ((tile_data >> 15) & 1) << 7;
    for (u32 i = 0; i < 4; i++) {
        const u32 offset = hflip ? 3 - i : i;
        const u8 px2 = ptr[fetch_order[offset]];
        u8 px[2];
        px[hflip] = px2 >> 4;
        px[hflip ^ 1] = px2 & 15;
        for (unsigned char j : px) {
            slice->pattern[pattern_idex++] = priority | (j ? (palette | j) : 0);
        }
    }

    tile_col = (tile_col + 1) & foreground_width_mask;
    tile_data = VRAM_read(nt_base_addr + (tile_row * foreground_width) + tile_col);

    tile_addr = (tile_data & tile_index_mask) << (5 + il);
    vflip = (tile_data >> 12) & 1;
    tile_addr += (vflip ? (fine_mask - fine_row) : fine_row) << 2;

    ptr = reinterpret_cast<u8 *>(VRAM) + tile_addr;
    hflip = (tile_data >> 11) & 1;
    palette = ((tile_data >> 13) & 3) << 4;
    priority = ((tile_data >> 15) & 1) << 7;
    for (u32 i = 0; i < 4; i++) {
        u32 offset = hflip ? 3 - i : i;
        u8 px2 = ptr[fetch_order[offset]];
        u8 px[2];
        px[hflip] = px2 >> 4;
        px[hflip ^ 1] = px2 & 15;
        for (unsigned char j : px) {
            slice->pattern[pattern_idex++] = priority | (j ? (palette | j) : 0);
        }
    }
}

struct spr_out {
    u32 hpos, vpos;
    u32 hsize, vsize;
    u32 priority, palette;
    u32 vflip, hflip;
    u32 gfx; // tile # in VRAM
};

u32 core::fetch_sprites(spr_out *sprites, u32 vcount, u32 field, u32 sprites_max_on_line)
{
    // In interlace double-res the sprite Y space doubles: 10-bit Y, 256 offset, 16-line cells.
    const u32 il = (io.interlace_mode == IM_double_res) ? 1u : 0u;
    const u32 compare_y = (il ? ((vcount << 1) | (field & 1u)) : vcount) + (128u << il);
    u16 *sprite_table_ptr = VRAM + io.sprite_table_addr;
    u32 num = 0;
    u16 next_sprite = 0;
    u32 tiles_on_line = 0;
    const u32 sprites_total_max = latch.h40 ? 80 : 64;
    for (u32 i = 0; i < sprites_total_max; i++) {
        const u16 *sp = sprite_table_ptr + (4 * next_sprite);
        next_sprite = sp[1] & 127;

        sprites->vpos = sp[0] & (il ? 0x3FFu : 0x1FFu);
        sprites->vsize = ((sp[1] >> 8) & 3) + 1;

        const u32 sprite_max = sprites->vpos + (sprites->vsize * (8u << il));
        if ((compare_y >= sprites->vpos) && (compare_y < sprite_max)) {
            sprites->hpos = sp[3] & 0x1FF;
            if (sprites->hpos == 0) {
                if (num==0 && !line.dot_overflow) continue; // Masking not effective if first sprite and no overflow
                return num;
            }
            sprites->hsize = ((sp[1] >> 10) & 3) + 1;
            sprites->hflip = (sp[2] >> 11) & 1;
            sprites->vflip = (sp[2] >> 12) & 1;
            sprites->palette = ((sp[2] >> 13) & 3) << 4;
            sprites->gfx = sp[2] & 0x7FF;
            sprites->priority = (sp[2] >> 15) & 1;

            tiles_on_line += sprites->hsize;

            sprites++;
            num++;
        }
        if ((tiles_on_line >= line.sprite_patterns) || (num >= sprites_max_on_line)) break;
        if ((next_sprite == 0) || (next_sprite >= sprites_total_max)) break;
    }
    //u32 delay = sprites_max_on_line - num

    return num;
}

static inline u32 sprite_tile_index(u32 tile_x, u32 tile_y, u32 hsize, u32 vsize, u32 hflip, u32 vflip)
{
    const u32 ty = vflip ? (vsize-1) - tile_y : tile_y;
    const u32 tx = hflip ? (hsize-1) - tile_x : tile_x;
    return (vsize * tx) + ty;
}

void core::render_sprites()
{
    // Render sprites for the next line!
    const bool wraps = bus->clock.vdp.vcount == (bus->clock.timing.frame.scanlines_per-1);
    const i32 vc = wraps ? 0 : bus->clock.vdp.vcount + 1;
    if (vc > bus->clock.vdp.bottom_rendered_line) return;
    const u32 field = (bus->clock.vdp.field ^ (wraps ? 1u : 0u)) & 1u;

    for (auto & s : sprite_line_buf) s = {};

    spr_out sprites[20]; // Up to 20 can be visible on a line!

    const u32 num_sprites = fetch_sprites(&sprites[0], vc, field, line.sprite_mappings);

    const i32 xmax = latch.h40 ? 320 : 256;

    const u32 il = (io.interlace_mode == IM_double_res) ? 1u : 0u;
    const u32 cur_y = (il ? ((static_cast<u32>(vc) << 1) | field) : static_cast<u32>(vc)) + (128u << il);
    const u32 sprite_tile_mask = il ? 0x3FFu : 0x7FFu; // pattern index wraps inside 64K VRAM
    u32 total_tiles = 0;
    u32 max_tiles = latch.h40 ? 40 : 32;
    u32 dot_overflow_amount = latch.h40 ? 40 : 32;
    u32 dot_overflow_triggered = 0;

    for (u32 spr=0; spr < num_sprites; spr++) {
        // Render sprite from left to right
        spr_out *sp = &sprites[spr];
        //u32 x_right = 128 + (latch.h40 ? 320 : 256);
        //u32 tile_stride = sp->vsize;

        u32 y_min = sp->vpos;
        u32 sp_line = cur_y - y_min;
        const u32 sfine_mask = 7u + (il << 3);
        u32 fine_row = sp_line & sfine_mask;
        u32 sp_ytile = sp_line >> (3 + il);
        u32 tile_y_addr_offset = (sp->vflip ? (sfine_mask - fine_row) : fine_row) << 2;

        //if (bus->clock.vdp.vcount == 80) printf("\nSPRITE NUM:%d HSIZE: %d VSIZE:%d", spr, sp->hsize, sp->vsize);
        for (u32 tx = 0; tx < sp->hsize; tx++) { // Render across tiles...
            const u32 tile_num = (sp->gfx + sprite_tile_index(tx, sp_ytile, sp->hsize, sp->vsize, sp->hflip, sp->vflip)) & sprite_tile_mask;
            const u32 tile_addr = (tile_num << (5 + il)) + tile_y_addr_offset;
            i32 x = (static_cast<i32>(sp->hpos) - 128) + (static_cast<i32>(tx) * 8);
            const u8 *ptr = reinterpret_cast<u8 *>(VRAM) + tile_addr;
            for (u32 byte = 0; byte < 4; byte++) { // 4 bytes per 8 pixels
                const u32 offset = sp->hflip ? 3 - byte : byte;
                const u8 px2 = ptr[fetch_order[offset]];
                u32 px[2];
                px[sp->hflip] = px2 >> 4;
                px[sp->hflip ^ 1] = px2 & 15;
                for (unsigned int v : px) {
                    if ((x >= 0) && (x < xmax)) {
                        //if (v != 0) { // If there's not already a sprite pixel here, and ours HAS something other than transparent...
                            auto *p = &sprite_line_buf[x];
                            if ((p->has_px) && ((p->color & 15) != 0)) {
                                sprite_collision = 1;
                            }
                            else {
                                p->has_px = 1;
                                p->priority = sp->priority;
                                p->color = sp->palette | v;
                            }
                        //}
                    }
                    x++;
                }
            }
            total_tiles++;
            if (total_tiles >= dot_overflow_amount) {
                dot_overflow_triggered = 1;
            }
            if (total_tiles >= line.sprite_patterns) {
                line.dot_overflow = dot_overflow_triggered;
                return;
            }
        }
    }
    line.dot_overflow = dot_overflow_triggered;
}

template<bool do_debug>
void core::output_16()
{
    // Point of this function is to render 16 pixels outta the ringbuffer, to the pixelbuffer. Also combine with sprites and priority.
    // At this point, there will be 16-31 pixels in the ring buffer.
    const u32 wide = latch.h40 ? 4 : 5;
    const u32 xmax = latch.h40 ? 320 : 256;
    for (u32 num = 0; num < 16; num++) {
        auto *ring0 = ringbuf[PLANE_A].buf + ringbuf[PLANE_A].head;
        auto *ring1 = ringbuf[PLANE_B].buf + ringbuf[PLANE_B].head;
        ringbuf[PLANE_A].head = (ringbuf[PLANE_A].head + 1) & 31;
        ringbuf[PLANE_B].head = (ringbuf[PLANE_B].head + 1) & 31;
        ringbuf[PLANE_A].num--;
        ringbuf[PLANE_B].num--;
        if constexpr(do_debug) {
            debug.px_displayed[bus->clock.current_back_buffer][0][(ring0->bg_table_y * 32) + (ring0->bg_table_x >> 5)] |= 1 << (ring0->bg_table_x & 31);
            debug.px_displayed[bus->clock.current_back_buffer][1][(ring1->bg_table_y * 32) + (ring1->bg_table_x >> 5)] |= 1 << (ring1->bg_table_x & 31);
        }
        //printf("BACKBUFFER %d", bus->clock.current_back_buffer);
        if (line.screen_x >= xmax) continue;

        // We've got out ringbuffer. Now get our sprite pixel...
        auto *sprite = sprite_line_buf + line.screen_x;

#define PX_NONE 0
#define PX_A 1
#define PX_B 2
#define PX_SP 3
#define PX_BG 4
        // Using logic from Ares here.
        // I originally had my own. Then I went to do shadow&highlight, and use Ares logic.
        // I couldn't get it to work. Then I tried making my own again and realized I was just reproducing Ares but
        //  understanding it, so gave in.

#define solid_sprite (sprite->has_px && (sprite->color & 15))
#define above_sprite (solid_sprite && sprite->priority)
#define solid(plane) (ring##plane->has && (ring##plane->color & 15))
#define above(plane) (solid(plane) && ring##plane->priority)

        u32 bg = PX_NONE;
        u32 fg = PX_NONE;
        if (above(0) || (solid(0) && (!above(1)))) {
            bg = PX_A;
        }
        else {
            if (solid(1)) {
                bg = PX_B;
            }
            else
            {
                bg = PX_BG;
            }
        }
        if (above_sprite || (solid_sprite && (!above(1)) && (!above(0))))
            fg = PX_SP;
        else
            fg = bg;

        u32 pixel = fg; // Output pixel will now be sprite or backgorund color or A or B
        u32 mode = 1; // 0 = shadow, 1 = normal, 2 = hightlight

        if(io.enable_shadow_highlight) {
            mode = ring0->priority || ring1->priority;
            if(fg == PX_SP) switch(sprite->color) {
                    case 0x0E:
                    case 0x1E:
                    case 0x2E: mode = 1; break;
                    case 0x3E: mode += 1; pixel = bg; break;
                    case 0x3F: mode = 0; pixel = bg; break;
                    default: mode |= sprite->priority; break;
                }
        }
        u32 src = 0;
        u32 final_color = 0;
        switch(pixel) {
            case PX_A:
                final_color = ring0->color;
                break;
            case PX_B:
                final_color = ring1->color;
                src = 1;
                break;
            case PX_SP:
                final_color = sprite->color;
                src = 2;
                break;
            case PX_BG:
                final_color = io.bg_color;
                src = 3;
                break;
            default:
                assert(1==2);
                break;
        }

        assert(final_color < 64);
        final_color = CRAM[final_color] | (mode << 10) | (src << 12);
        for (u32 i = 0; i < wide; i++) {
            assert(cur_pixel < (1280*240));
            cur_output[cur_pixel] = final_color;

            cur_pixel++;
            assert(cur_pixel <= (1280*240));
        }
        line.screen_x++;
    }
}

template<bool do_debug>
void core::render_16_more()
{
    if (bus->clock.vdp.vcount > bus->clock.vdp.bottom_rendered_line) return;
    // Fetch a slice
    u32 vscrolls[2];
    get_vscrolls(fetcher.column, vscrolls);
    const u32 plane_wrap = io.foreground_width_mask_pixels;

    // Dump to ringbuffer
    slice slice;
    for (u32 plane = 0; plane < 2; plane++) {
        if ((plane == 0) && window_transitions_on() && (fetcher.fine_x[0] != 0)) {
            const u32 head = ringbuf[0].head;
            ringbuf[0].head = (head + (fetcher.fine_x[0] + 1)) & 31;
        }

        fetch_slice(plane == 0 ? io.plane_a_table_addr : io.plane_b_table_addr, fetcher.hscroll[plane], vscrolls[plane], &slice, plane);
        //u32 col = fetcher.column;
        fetcher.hscroll[plane] = (fetcher.hscroll[plane] + 16) & plane_wrap;

        // If we just went from window to regular and (xscroll % 15) != 0, glitch time!
        if ((plane == 0) && window_transitions_off() && (fetcher.fine_x[0] != 0)) {
            render_to_ringbuffer(plane, &slice, 15 - fetcher.fine_x[0], 15);
        }

        render_to_ringbuffer(plane, &slice, 0, 15);
    }
    fetcher.hscroll[2] += 16;
    fetcher.column++;

    // Render 16 pixels from ringbuffer
    output_16<do_debug>();
}

template<bool do_debug>
void core::render_left_column()
{
    // Fetch left column. Discard xscroll pixels, render the rest.
    //printf("\nRENDER LEFT COLUMN line:%d", bus->clock.vdp.vcount);
    if (bus->clock.vdp.vcount > bus->clock.vdp.bottom_rendered_line) return;
    const u32 plane_wrap = (8 * io.foreground_width) - 1;

    u32 vscrolls[2];
    get_vscrolls(-1, vscrolls);
    // Now draw 0-15 pixels of each one out to the ringbuffer...
    slice slice;
    for (u32 pl = 0; pl < 2; pl++) {
        const u32 plane = pl;
        const u32 hs = fetcher.hscroll[plane];
        fetch_slice(plane == 0 ? io.plane_a_table_addr : io.plane_b_table_addr, hs & 0x3F0, vscrolls[plane], &slice, plane);
        const u32 fine_x = fetcher.fine_x[plane];
        if ((((plane == 0) && (!in_window())) || (plane == 1)) && (fine_x > 0)) {
            render_to_ringbuffer(plane, &slice, 16 - fine_x, 15);
        }
        fetcher.hscroll[plane] = (fetcher.hscroll[plane] + fine_x) & plane_wrap;
    }

    // Now that the initial data and pixel load is done, do one more regular one!
    render_16_more<do_debug>();
}

template void core::render_line_fast<true>();
template void core::render_line_fast<false>();

template<bool do_debug>
void core::render_line_fast()
{
    const bool blanked = ((bus->clock.vdp.vblank_active) &&
                          (bus->clock.vdp.vcount != (bus->clock.timing.frame.scanlines_per - 1)))
                         || (!io.enable_display);
    if (blanked) return;
    if (bus->clock.vdp.vcount > bus->clock.vdp.bottom_rendered_line) return;

    render_left_column<do_debug>();
    for (u32 c = 1; c < 20; c++)
        render_16_more<do_debug>();
}

template void core::render_line_event<true>(void *, u64, u64, u32);
template void core::render_line_event<false>(void *, u64, u64, u32);

template<bool do_debug>
void core::render_line_event(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    if (th->bus->fast_vdp && !th->command.pending)
        th->render_line_fast<do_debug>();
}

template void core::do_cycle<true>();
template void core::do_cycle<false>();

template<bool do_debug>
void core::do_cycle()
{
    bus->timing.vdp_cycles++;
    if (irq.delay) { if (--irq.delay == 0) bus->update_irqs<do_debug>(); }
    u32 run_dma = 0;

    display->scan_x+=2;
    bus->clock.vdp.hcount+=2;

    sc_slot++;
    // Do FIFO if this is an external slot
    slot_kinds sk = slot_array[sc_array][sc_slot];
    switch(sk) {
        case slot_sprite_pattern:
            line.sprite_patterns += io.enable_display;
            break;
        case slot_sprite_mapping:
            line.sprite_mappings += io.enable_display;
            break;
        case slot_external_access:
            if (!fifo_empty()) { fifo_run_slot<do_debug>(); break; }
            sc_skip++;
            run_dma = sc_skip & 1;
            break;
        case slot_layer_b_pattern_first_trigger:
            render_left_column<do_debug>();
            break;
        case slot_layer_b_pattern_trigger:
            render_16_more<do_debug>();
            break;
        default: break;
    }

    if (!latch.h40) { // h32
        switch(sc_slot) {
            case 6:
                hblank(0);
                break;
            case 164:
                hblank(1);
                break;
        }
    }
    else {
        switch(sc_slot) {
            case 3:
                hblank(0);
                break;
            case 197:
                hblank(1);
                break;
        }
    }
    run_dma |= (io.enable_display ^ 1);
    if (command.pending && dma.enable && !dma.fill_pending && dma.mode <= 1) {
        if (!fifo_full()) dma_run_if_ready<do_debug>();
    }
    else if (run_dma) {
        dma_run_if_ready<do_debug>();
    }
}

}
