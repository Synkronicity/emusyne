//
// Created by . on 7/25/24.
//

#include <cstdio>

#include "mac_display.h"
#include "mac_bus.h"

namespace mac {
#define SCREEN_WIDTH 512
#define SCREEN_HEIGHT 342

void DISPLAY::do_sound_and_pwm() {
    u32 base = (bus->via.regs.ORA & 0x08) ? pwm_base_addr : pwm_alt_base_addr;
    u32 v = base + bus->clock.crt.vpos;
    u16 data = bus->RAM[v & bus->RAM_mask];
    u8 sample = data & 0xFF;
    bus->iwm.update_pwm(sample);
    if (bus->sound.ring) {
        // Unsigned 8-bit waveform centered at 128
        f32 f = (static_cast<f32>(sample) - 128.0f) / 128.0f;
        bus->sound.ring->push(f, f);
    }
}

void DISPLAY::scanline_visible(core *bus)
{
    if ((bus->clock.crt.hpos & 15) == 0) {
        bus->display.output_shifter = bus->RAM[bus->display.read_addr];
        bus->display.read_addr++;
        bus->ram_contended = true;
    }
    else bus->ram_contended = false;
    if (bus->clock.crt.hpos >= 512) return;
    for (u32 i = 0; i < 2; i++) {
        *bus->display.cur_output = (bus->display.output_shifter >> 15) & 1;
        bus->display.cur_output++;
        bus->display.output_shifter <<= 1;
    }
}

void DISPLAY::scanline_vblank(core* bus)
{
}
void DISPLAY::new_frame()
{
    bus->clock.master_frame++;
    bus->clock.crt.vpos = 0;
    crt->scan_x = crt->scan_y = 0;
    scanline_func = &scanline_visible;
    // Swap buffer we're drawing to...
    crt->active_draw_buffer ^= 1;
    cur_output = static_cast<u8 *>(crt->output[crt->active_draw_buffer]);
    bus->apply_mouse(); // once per VBL, matching the real OS's "Mouse" VBL task cadence
    bus->apply_keyboard();
}
// & 0x40

// change bit 14 to be same as reg2 bit6
// ((& 0x40) ^ 0x40) << 8
//

#define DISPLAY_BASE (0x12700 >> 1)
#define SOUND_MAIN (0x1FDOO >> 1)
#define SOUND_ALTERNATE (0x1A100 >> 1)

#define MAC128K_MAIN_BUF (0x1A700 >> 1)
#define MAC128K_ALTERNATE_BUF (0x12700 >> 1)
#define MAC128K_AUDIO_BUF (0x1FD00 >> 1)
#define MAC128K_ALTERNATE_AUDIO_BUF (0x1A100 >> 1)
#define DISPLAY_BASE (0x12700 >> 1)
#define MAC512K_OFFSET (0x60000 >> 1)

void DISPLAY::calc_display_addr()
{
    // Both framebuffers sit at the top of RAM: main = RAM_END-0x5900, alternate = RAM_END-0xD900.
    u32 base_addr = (bus->RAM_size - 0x5900) >> 1;

    // we need xpos/16    so >> 4. because each word is 16 pixels
    // and ypos * 32 so << 5       because each line is 32 words
    read_addr = base_addr +
                              (bus->clock.crt.hpos >> 4) + // current X location
                              (bus->clock.crt.vpos << 5); // current y position
}

void DISPLAY::update_irqs()
{
    IRQ_out = IRQ_signal;
    if (IRQ_out) {
        bus->via.regs.IFR |= 2;
        bus->via.irq_sample();
    }
}

DISPLAY::DISPLAY(core* parent) : bus(parent)
{
    pwm_base_addr = pwm_alt_base_addr = 0;
}

void DISPLAY::new_scanline()
{
    bus->clock.crt.hpos = 0;
    crt->scan_x = 0;
    crt->scan_y++;
    bus->clock.crt.vpos++;

    switch(bus->clock.crt.vpos) {
        case 342: // vblank start
            IRQ_signal = 1;
            update_irqs();
            scanline_func = &scanline_vblank;
            break;
        case 370: // vblank end, new frame
            IRQ_signal = 0;
            update_irqs();
            new_frame();
            scanline_func = &scanline_visible;
            break;
    }

    calc_display_addr();
}

void DISPLAY::step2()
{
    // Draw two pixels
    /*
     * Frame timings are...
     * 512 x 342 visible pixels.  +192 hblank pixels = 704 total
     * 28 vblank lines  = 370 total. = 260480 per frame
     */

    scanline_func(bus);

    crt->scan_x += 2;
    bus->clock.crt.hpos += 2;
    if (bus->clock.crt.hpos == 512) {
        // do sound and PWM!
        bus->display.do_sound_and_pwm();
    }
    if (bus->clock.crt.hpos >= 704) new_scanline();
}

bool DISPLAY::in_hblank()
{
    return bus->clock.crt.hpos > 512;
}

void DISPLAY::reset()
{
    /*
Macintosh 128K, the main screen buffer starts at $1A700 and the alternate buffer starts at
$12700; for a 512K Macintosh, add $60000 to these numbers.
     */
    pwm_base_addr = (bus->RAM_size - 0x300) >> 1;
    pwm_alt_base_addr = (bus->RAM_size - 0x5F00) >> 1;
    calc_display_addr();
    crt->scan_x = crt->scan_y = 0;
    crt->active_draw_buffer ^= 1;
    cur_output = static_cast<u8 *>(crt->output[crt->active_draw_buffer]);
    bus->clock.crt.hpos = bus->clock.crt.vpos = 0;
    scanline_func = &scanline_visible;
}
}
