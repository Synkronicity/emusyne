#include "quadra_bus.h"
#include "quadra_timing.h"
#include "helpers/audio_ring.h"
#include "helpers/hardware_session.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace macquadra {

void core::dafb_recalc_irq()
{
    nubus_slot_interrupt(0xF, dafb.int_status != 0);
}

u32 core::dafb_swatch_read(u32 reg, bool has_effect)
{
    switch (reg) {
        case 0x00: return dafb.swatch_mode;
        case 0x04: return dafb.int_enable;
        case 0x08: return dafb.int_status;
        case 0x0C: if (has_effect) { dafb.int_status &= ~4u; dafb_recalc_irq(); } return 0; // clear cursor int
        case 0x14: if (has_effect) { dafb.int_status &= ~1u; dafb_recalc_irq(); } return 0; // clear VBL int
        case 0x18: return dafb.cursor_line;
        case 0x1C: return dafb.anim_line;
        default: break;
    }
    if (reg >= 0x24 && reg <= 0x48) return dafb.hparams[(reg - 0x24) >> 2];
    if (reg >= 0x4C && reg <= 0x64) return dafb.vparams[(reg - 0x4C) >> 2];
    return 0;
}

void core::dafb_swatch_write(u32 reg, u32 val)
{
    val &= 0xFFF; // every Swatch register is 12 bits wide
    switch (reg) {
        case 0x00: dafb.swatch_mode = val; return;
        case 0x04:
            dafb.int_enable = val;
            if (!(val & 1)) dafb.int_status &= ~1u;
            if (!(val & 4)) dafb.int_status &= ~4u;
            dafb_recalc_irq();
            return;
        case 0x0C: dafb.int_status &= ~4u; dafb_recalc_irq(); return;
        case 0x14: dafb.int_status &= ~1u; dafb_recalc_irq(); return;
        case 0x18: dafb.cursor_line = val; return;
        case 0x1C: dafb.anim_line = val; return;
        default: break;
    }
    if (reg >= 0x24 && reg <= 0x48) { dafb.hparams[(reg - 0x24) >> 2] = val; return; }
    if (reg >= 0x4C && reg <= 0x64) { dafb.vparams[(reg - 0x4C) >> 2] = val; return; }
}

// DAFB framebuffer + AC842 RAMDAC registers: values are the low 12 bits of the longword;
// RAMDAC bytes: low 8.
void core::dafb_reg_write(u32 byter, u32 val)
{
    switch (byter) {
        case 0x000: dafb.fb_base = (dafb.fb_base & 0x1E0u) | ((val & 0xFFF) << 9); return; // base 20:9
        case 0x004: dafb.fb_base = (dafb.fb_base & ~0x1E0u) | ((val & 0xF) << 5); return; // base 8:5
        case 0x008: dafb.fb_stride = (val & 0xFFF) << 2; return; // words -> bytes
        case 0x200: dafb.clut_addr = val & 0xFF; dafb.clut_stage = 0; return; // CLUT address latch
        case 0x210: // CLUT R,G,B stream
            dafb.clut_rgb[dafb.clut_stage++] = static_cast<u8>(val & 0xFF);
            if (dafb.clut_stage >= 3) {
                dafb.clut_stage = 0;
                dafb.clut[dafb.clut_addr & 0xFF] = 0xFF000000u | (dafb.clut_rgb[2] << 16) |
                                                   (dafb.clut_rgb[1] << 8) | dafb.clut_rgb[0];
                dafb.clut_addr++;
            }
            return;
        case 0x220: // AC842 pixel-bus control: bits 4:2 pick the depth
            switch (val & 0x1C) {
                case 0x00: dafb.fb_depth = 1; break;
                case 0x08: dafb.fb_depth = 2; break;
                case 0x10: dafb.fb_depth = 4; break;
                case 0x18: dafb.fb_depth = 8; break;
                case 0x1C: dafb.fb_depth = 24; break;
            }
            return;
        default: return;
    }
}

// The Swatch's video timing: VBL is raised entering vertical blanking and the cursor interrupt
// on its own programmed line, both only while enabled, and both latch until the driver clears
// them. VAL, the end of the active display, is in half-lines.
void core::dafb_line_tick()
{
    const u32 vtotal = dafb.vparams[6] >> 1; // VFPEQ, half-lines
    if (vtotal < 2) return;
    const u32 vbl_line = (dafb.vparams[4] >> 1) ? (dafb.vparams[4] >> 1) : vtotal; // VAL
    dafb.scanline++;
    if (dafb.scanline >= vtotal) dafb.scanline = 0;
    if (dafb.scanline == vbl_line) {
        apply_absolute_mouse();
        dafb_scanout();
    }
    u32 raised = 0;
    if ((dafb.int_enable & 1) && dafb.scanline == vbl_line) raised |= 1;
    if ((dafb.int_enable & 4) && dafb.scanline == dafb.cursor_line) raised |= 4;
    if (raised) {
        dafb.int_status |= raised;
        dafb_recalc_irq();
    }
}

// A NuBus slot's interrupt line: slots are $9..$F; the state byte is active low, and CA1 follows
// the wire-OR as a level; the VIA edge-detects it.

} // namespace macquadra
