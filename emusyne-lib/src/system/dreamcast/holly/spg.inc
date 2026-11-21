void core::vblank_in()
{
    in_vblank = 1;
#if DC_RENDLOG
    g_vbl_count++;
#endif
    if (SPG_CONTROL.interlace) spg_field ^= 1;
    else spg_field = 0;
    {
        u32 fb_size = (FB_R_SIZE.fb_y_size + 1) * (FB_R_SIZE.fb_x_size + FB_R_SIZE.fb_modulus) * 4;
        u32 sof = (SPG_CONTROL.interlace ? FB_R_SOF2.field : FB_R_SOF1.field) << 2;
        fb_watch_lo = sof & 0x7FFFFF;
        fb_watch_hi = fb_watch_lo + fb_size;
        // No render this frame, and the CPU/DMA wrote the buffer now scanned out -- this frame, or before it was
        // flipped to (cpu_fb_pages: since the last render) -- so the display shows that VRAM directly.
        if (render_happened) hw_snap.fb_direct = false;
        else if ((fb_dirty || cpu_wrote_range(fb_watch_lo, fb_watch_hi)) && FB_R_CTRL.fb_enable)
            hw_snap.fb_direct = true;
        render_happened = false;
        fb_dirty = false;
        if (!render_skip) {
            // A host renderer scans VRAM out (copy_fb) for the frames that show it.
            if (host_renderer.vblank) host_renderer.vblank(host_renderer.context);
            else copy_fb();
        }
    }
    bus->sb.raise_interrupt(hirq_vblank_in, -1);
#if DC_DIAG
    // The raised-interrupt histogram and the render/frame rate, every 60 vblanks.
    static u32 vblank_count = 0;
    if (++vblank_count % 60 == 0) {
        static const char *bank_names[3] = {"NRM", "EXT", "ERR"};
        printf("\n[HOLLY @vb%u] interlace=%u renders/60=%llu ta_inits/60=%llu |", vblank_count, SPG_CONTROL.interlace, g_render_starts, g_ta_inits);
        g_render_starts = 0;
        g_ta_inits = 0;
        for (u32 t = 0; t < 3; t++)
            for (u32 b = 0; b < 32; b++)
                if (g_holly_irq_cnt[t][b]) printf(" %s%u=%llu", bank_names[t], b, g_holly_irq_cnt[t][b]);
    }
#endif
}

u32 core::get_SPG_line() {
    u32 cycle_num = get_frame_cycle();
    return cycle_num / timing.cycles_per_line;
}

u32 core::get_frame_cycle() {
    return static_cast<u32>(bus->master_cycles - frame_start_cycle);
}

// Bake a light-gun aim into SPG_TRIGGER_POS. The DC's external-trigger input latches the raster H/V
// counters when the gun's photodiode sees the beam; we synthesise the same latch from the host cursor's
// guest-screen coords. H = x + active-start offset, V = y
// per field in interlace) + the display's first active line. The low bit of each is dithered every poll
// because a byte-identical re-read reads as no-signal on real HW / games. Called from the
// maple gun's GET_CONDITION, so the value is ready by the time the game reads it after the poll completes.
void core::arm_lightgun(i32 x, i32 y) {
    if (x < 0 || y < 0 || x >= 640 || y >= 480) { // off-screen: the gun sees no beam
        SPG_TRIGGER_POS = 0; // V=H=0 reads as off-screen
        return;
    }
    // H/V counter offsets to the first active pixel.
    u32 v_pos = static_cast<u32>(y / (SPG_CONTROL.interlace ? 2 : 1)) + SPG_VBLANK_INT.vblank_out_line + 40;
    u32 h_pos = static_cast<u32>(x) + 347;
    v_pos ^= (lightgun_flip >> 1) & 1;
    h_pos ^= lightgun_flip & 1;
    lightgun_flip++;
    SPG_TRIGGER_POS = ((v_pos & 0x3FF) << 16) | (h_pos & 0x3FF);
}


void core::vblank_out() {
    in_vblank = 0;
    bus->sb.raise_interrupt(hirq_vblank_out, -1);
    // TODO for TA
    //ta.list_type = HPL_none;

    if ((bus->maple.SB_MDTSEL == 1) && bus->maple.SB_MDEN) {
        bus->maple.dma_init();
    }
}

u64 core::schedule_frame(scheduler_callback vblankfunc, u64 cur_clock) {
    u64 frame_start = cur_clock;
    for (u32 line = 0; line < SPG_LOAD.vcount; line++) {
        if (line == SPG_VBLANK_INT.vblank_out_line) {
            bus->scheduler.only_add_abs(cur_clock, 0, bus, vblankfunc, nullptr);
        }
        if (line == SPG_VBLANK_INT.vblank_in_line) {
            bus->scheduler.only_add_abs(cur_clock, 1, bus, vblankfunc, nullptr);
        }
        cur_clock += timing.cycles_per_line;
    }
    schedule_hblank(frame_start, false);
    return cur_clock;
}

static void hblank_event(void *ptr, u64 key, u64 clock, u32 jitter) {
    static_cast<core *>(ptr)->hblank_fire();
}

// SPG_HBLANK_INT raises the HBLANK-in interrupt (SB_ISTNRM bit 5) at a programmed
// scanline. mode 0 = once per frame at line_comp_val; mode 2 = every line.
void core::schedule_hblank(u64 frame_start_clock, bool from_write) {
    if (!from_write) {
        hblank_frame_start = frame_start_clock;
        hblank_line = 0;
    }
    u32 mode = SPG_HBLANK_INT.hblank_int_mode;
    if ((mode != 0 && mode != 2) || !timing.cycles_per_line) return;
    u32 line = (mode == 0) ? SPG_HBLANK_INT.line_comp_val : 0;
    if (line >= SPG_LOAD.vcount) return;
    hblank_line = line;
    i64 target = static_cast<i64>(hblank_frame_start) + line * timing.cycles_per_line;
    if (from_write && target <= static_cast<i64>(bus->master_cycles)) return;
    if (hblank_still_sch) bus->scheduler.delete_if_exist(hblank_sch_id);
    hblank_sch_id = bus->scheduler.only_add_abs(target, 0, this, &hblank_event, &hblank_still_sch);
}

void core::hblank_fire() {
    bus->sb.raise_interrupt(hirq_hblank_in, -1);
    if (SPG_HBLANK_INT.hblank_int_mode == 2 && (hblank_line + 1) < SPG_LOAD.vcount) {
        hblank_line++;
        i64 target = static_cast<i64>(hblank_frame_start) + hblank_line * timing.cycles_per_line;
        hblank_sch_id = bus->scheduler.only_add_abs(target, 0, this, &hblank_event, &hblank_still_sch);
    }
}

void core::recalc_frame_timing() {
    // Derive the per-line / per-frame cadence from the video pixel clock the way Flycast does
    // (spg.cpp CalculateSync): line cycles = SH4_clock * (hcount+1) / pixel_clock, halved when
    // interlaced; pixel clock is the 27 MHz dot clock, halved unless FB_R_CTRL.vclk_div selects the
    // full rate. This tracks VGA (vclk_div=1, interlace=0, 480p) vs TV (vclk_div=0, interlace=1, 480i)
    // instead of assuming a fixed 59.94 Hz frame -- so the scanline counter (get_SPG_line) and the
    // hblank/vblank schedule stay correct in either mode. Re-run on any SPG_LOAD / SPG_VBLANK_INT /
    // SPG_CONTROL / FB_R_CTRL write that can change these inputs.
    if (!SPG_LOAD.hcount || !SPG_LOAD.vcount) return;
    u32 pixel_clock = 27'000'000u / (FB_R_CTRL.vclk_div ? 1u : 2u);
    u64 line_cycles = static_cast<u64>(CYCLES_PER_SEC) * (SPG_LOAD.hcount + 1) / pixel_clock;
    if (SPG_CONTROL.interlace) line_cycles /= 2;
    timing.cycles_per_line = line_cycles;
    timing.cycles_per_frame = static_cast<u64>(SPG_LOAD.vcount + 1) * line_cycles;
    timing.interrupt.vblank_in_start = SPG_VBLANK_INT.vblank_in_line * line_cycles;
    timing.interrupt.vblank_out_start = SPG_VBLANK_INT.vblank_out_line * line_cycles;
    if (display && timing.cycles_per_frame)
        display->set_fps(static_cast<f64>(CYCLES_PER_SEC) / static_cast<f64>(timing.cycles_per_frame));
}
