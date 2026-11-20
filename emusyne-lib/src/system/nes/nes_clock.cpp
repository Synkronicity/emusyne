//
// Created on 2/5/2024.
//

#include "nes_clock.h"

namespace NES {

void CLOCK::reset()
{
    nmi = 0;
    master_clock = 0;
    master_frame = 0;
    cpu_master_clock = 0;
    ppu_master_clock = 0;
    //sound_master_clock = 0;
    //vblank = 0;
    ppu_y = 0;
    frame_odd = 0;
    frames_since_restart = 0;

    master_clock = master_frame = 0;

    frames_since_restart = 0;

    cpu_master_clock = apu_master_clock = ppu_master_clock = 0;
    trace_cycles = 0;

}

void CLOCK::set_pal()
{
    // PAL NES: 341 dots/line x 312 lines, 240 visible + 1 post + 70 vblank + 1 pre-render;
    // 16:5 CPU:PPU divisors, ~50.007Hz.
    timing.master_clock_hz = 26601712.0;
    timing.fps = 50;
    timing.apu_counter_rate = 50;
    timing.cpu_divisor = 16;
    timing.ppu_divisor = 5;
    timing.vblank_start = 241;
    timing.vblank_end = 311;
    timing.ppu_pre_render = 311;
    timing.skip_odd_dot = false;
}
} // namespace NES
