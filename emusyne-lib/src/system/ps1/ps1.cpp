#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <math.h>

#include "helpers/scheduler.h"
#include "helpers/color.h"
#include "ps1.h"
#include "helpers/hardware_session.h"
#include "ps1_bus.h"
#include "gpu/ps1_gpu.h"
#include "ps1_debugger.h"
#include "peripheral/ps1_sio.h"
#include "peripheral/ps1_digital_pad.h"
#include "ps1_display_values.h"

#include "component/cpu/r3000/r3000.h"

#include "helpers/multisize_memaccess.h"
#include "helpers/physical_io.h"
#include "helpers/serialize/serialize.h"

namespace PS1 { struct core; void reg_timer_cbs(core *bus, scheduler_t &s); }
void ps1_reg_dma(PS1::core *bus, scheduler_t &s);
void ps1_reg_mdec(PS1::core *bus, scheduler_t &s);
void ps1_reg_spu(PS1::core *bus, scheduler_t &s);
void ps1_reg_cdrom(PS1::core *bus, scheduler_t &s);
void ps1_reg_sio(PS1::core *bus, scheduler_t &s);

// 240x160, but 308x228 with v and h blanks

jsm_system *PS1_new(bool pal)
{
    return new PS1::core(!pal);
}

void PS1_delete(jsm_system *sys) {
    delete sys;
}

namespace PS1 {

static constexpr f64 SPU_SAMPLE_RATE = 44100.0;

static void sch_sample_audio(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
    th->sample_audio();
}

//typedef void (*scheduler_callback)(void *bound_ptr, u64 user_key, u64 current_clock, u32 jitter);
static void vblank(void *bound_ptr, u64 key, u64 current_clock, u32 jitter)
{
    // First function call on a new frame
    auto *th = static_cast<core *>(bound_ptr);
    static u64 last = 0;
    u64 diff = current_clock - last;
    last = current_clock;
    //printf("\nVBLANK @cycle:%lld diff:%lld val:%lld", th->clock.master_cycle_count, diff, key);
    th->set_irq(IRQ_VBlank, key);
    if (key == 0) {
        th->gpu.new_frame();
        th->gpu_capture_on_new_frame();
        th->prepare_output_frame();
    }
    else {
        // The picture is scanned out of VRAM during the displayed lines, which end here: what a game does to
        // VRAM during vblank shows in the next frame, not this one.
        th->present_screen();
        th->break_on_flip();
    }
    th->clock.in_vblank = key;
    th->timers[1].vblank(key);
    if (false) {
        printf("\n7A520: ");
        for (u32 i = 0; i < 16; i++) {
            u32 addr = 0x7A520 + (i * 2);
            u32 data = cR16(th->gpu.VRAM, addr);
            printf("%04x ", data);
        }
    }
}

static void hblank(void *bound_ptr, u64 key, u64 current_clock, u32 jitter)
{
    // Do what here?
    auto *th = static_cast<core *>(bound_ptr);
    th->clock.in_hblank = key;
    th->clock.hblank_clock += key;
    th->timers[0].hblank(key);
}

void do_next_scheduled_frame(void *bound_ptr, u64 key, u64 current_clock, u32 jitter)
{
    auto *th = static_cast<core *>(bound_ptr);
    th->schedule_frame(current_clock - jitter, 0);
}

static inline f32 i16_to_float(i16 val)
{
    return ((static_cast<f32>(static_cast<i32>(val) + 32768) / 65535.0f) * 2.0f) - 1.0f;
}

static void sample_audio_debug_max(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    if (!debug::waveform2::wf_push_stereo(th->dbg.waveforms2.main_cache,
                                           i16_to_float(th->spu.sample_l),
                                           i16_to_float(th->spu.sample_r))) return;
    th->audio.next_sample_cycle_max += th->audio.master_cycles_per_max_sample;
    th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_sample_cycle_max), 0, th, &sample_audio_debug_max,
        nullptr, scheduler_identity(*th, PSCB_debug_audio_max));
}

static void sample_audio_to_stereo(core *th, debug::waveform2::wf *dw, i16 l, i16 r, bool &ee) {
    ee = debug::waveform2::wf_channel_enabled(th->audio.nosolo, dw);
    debug::waveform2::wf_push_stereo(dw, i16_to_float(l), i16_to_float(r));
}

static void sample_audio_debug_med(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
    // Stop if all medium waveform buffers are full (check first one)
    auto *dw0 = th->dbg.waveforms2.cd.chan_cache[0];
    if (!dw0 || dw0->user.buf_pos >= (dw0->samples_requested << 1)) return; // buffer full — stop

    sample_audio_to_stereo(th, th->dbg.waveforms2.cd.chan_cache[0], th->spu.capture.sample.cd_l, th->spu.capture.sample.cd_r, th->spu.capture.cd_ext_enable);
    sample_audio_to_stereo(th, th->dbg.waveforms2.reverb.chan_cache[0], th->spu.reverb.in_l, th->spu.reverb.in_r, th->spu.reverb.ext_enable_in);
    sample_audio_to_stereo(th, th->dbg.waveforms2.reverb.chan_cache[1], th->spu.reverb.sample_l, th->spu.reverb.sample_r, th->spu.reverb.ext_enable_out);
    sample_audio_to_stereo(th, th->dbg.waveforms2.reverb.chan_cache[2], th->spu.reverb.debug_l, th->spu.reverb.debug_r, th->spu.reverb.ext_enable_debug);
    sample_audio_to_stereo(th, th->dbg.waveforms2.reverb.chan_cache[3], th->spu.reverb.debug_l, th->spu.reverb.debug_r, th->spu.reverb.ext_enable_debug2);
    th->audio.next_sample_cycle_med += th->audio.master_cycles_per_med_sample;
    th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_sample_cycle_med), 0, th, &sample_audio_debug_med,
        nullptr, scheduler_identity(*th, PSCB_debug_audio_med));
}


static void sample_audio_debug_min(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
    bool any_remaining = false;
    for (i32 j = 0; j < 24; j++) {
        if (debug::waveform2::wf_push_mono(th->dbg.waveforms2.channels.chan_cache[j],
                                            i16_to_float(th->spu.voices[j].sample)))
            any_remaining = true;
    }
    if (!any_remaining) return; // all buffers full — stop
    th->audio.next_sample_cycle_min += th->audio.master_cycles_per_min_sample;
    th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_sample_cycle_min), 0, th, &sample_audio_debug_min,
        nullptr, scheduler_identity(*th, PSCB_debug_audio_min));
}



void core::schedule_frame(u64 start_clock, u32 is_first)
{
    if (!is_first) {
        //printf("\nNEW FRAME %lld", clock.master_frame);
        clock.master_frame++;
        clock.frame_cycle_start = start_clock;
    }
    else {
        if (audio.master_cycles_per_audio_sample == 0)
            audio.master_cycles_per_audio_sample = static_cast<f64>(clock.timing.cpu.hz) / SPU_SAMPLE_RATE;
        audio.cycles_per_frame = static_cast<f64>(clock.timing.frame.cycles);
        audio.next_sample_cycle = static_cast<f64>(start_clock) + audio.master_cycles_per_audio_sample;
        scheduler.only_add_abs(static_cast<i64>(audio.next_sample_cycle), 0, this, &sch_sample_audio, nullptr,
            scheduler_identity(*this, PSCB_sample_audio));
        // Debug waveform events are armed per-frame in finish_frame() when do_debug is true.
    }
    // Schedule out a frame!
    i64 cur_clock = start_clock;
    clock.cycles_left_this_frame += clock.timing.frame.cycles;

    // End VBlank
    scheduler.only_add_abs(cur_clock, 0, this, &vblank, nullptr, scheduler_identity(*this, PSCB_vblank));

    // x lines of end hblank, start hblank
    // somewhere in there, start vblank
    for (u32 line = 0; line < clock.timing.frame.lines; line++) {
        scheduler.only_add_abs_w_tag(cur_clock, 0, this, &hblank, nullptr, 1, scheduler_identity(*this, PSCB_hblank));
        if (line == clock.timing.frame.vblank.start_on_line) {
            scheduler.only_add_abs(cur_clock, 1, this, &vblank, nullptr, scheduler_identity(*this, PSCB_vblank));
        }

        scheduler.only_add_abs(cur_clock + clock.timing.scanline.cycles - clock.timing.scanline.hblank.cycles, 1, this,
            &hblank, nullptr, scheduler_identity(*this, PSCB_hblank));
        cur_clock += clock.timing.scanline.cycles;
    }

    scheduler.only_add_abs_w_tag(start_clock + clock.timing.frame.cycles, 0, this, &do_next_scheduled_frame, nullptr, 2,
        scheduler_identity(*this, PSCB_frame));
}

void core::set_audio_ring(audio_output_ring *ring)
{
    audio.output_ring = ring;
    // PS1 CPU clock: 33,868,800 Hz NTSC. SPU output: 44,100 Hz.
    // One audio sample every 768 CPU cycles (44100 * 768 ≈ 33,868,800).
    audio.cycles_per_frame = static_cast<f64>(clock.timing.frame.cycles);
    audio.master_cycles_per_audio_sample = static_cast<f64>(clock.timing.cpu.hz) / SPU_SAMPLE_RATE;
}

void core::amidog_print_console()
{
    static constexpr char args[3][15] = {"auto", "console", "release"};
    i32 arg_len = 2;
    i32 len = 0;

    for (i32 i = 0; i < arg_len; i++) {
        mainbus_write(static_cast<u32>(0x1f800004 + i * 4), 4, static_cast<u32>(0x1f800044 + len));
        i32 x;
        i32 n = strlen(args[i]) + 1;
        for (x = len; x < len + n; x++) {
            mainbus_write(static_cast<u32>(0x1f800044 + x), 1, args[i][x - len]);
        }

        len = x;
    }

    mainbus_write(0x1f800000, 4, arg_len);
}

void core::BIOS_patch_reset()
{
    memcpy(mem.BIOS, mem.BIOS_unpatched, 512 * 1024);
}

void core::BIOS_patch(u32 addr, u32 val)
{
    cW32(mem.BIOS, addr, val);
}

void core::sideload(multi_file_set &fs) {
    sideloaded.allocate(fs.files[0].buf.size);
    memcpy(sideloaded.ptr, fs.files[0].buf.ptr, fs.files[0].buf.size);
}


void core::setup_IRQs()
{
    IRQ_multiplexer.setup_irq(IRQ_VBlank, "vblank", IRQMBK_edge_0_to_1);
    IRQ_multiplexer.setup_irq(IRQ_GPU, "gpu", IRQMBK_edge_0_to_1);
    IRQ_multiplexer.setup_irq(IRQ_CDROM, "cdrom", IRQMBK_edge_0_to_1);
    IRQ_multiplexer.setup_irq(IRQ_DMA, "dma", IRQMBK_edge_0_to_1);
    IRQ_multiplexer.setup_irq(IRQ_TMR0, "tmr0", IRQMBK_edge_0_to_1);
    IRQ_multiplexer.setup_irq(IRQ_TMR1, "tmr1", IRQMBK_edge_0_to_1);
    IRQ_multiplexer.setup_irq(IRQ_TMR2, "tmr2", IRQMBK_edge_0_to_1);
    IRQ_multiplexer.setup_irq(IRQ_SIO0, "sio0_recv", IRQMBK_edge_0_to_1);
    IRQ_multiplexer.setup_irq(IRQ_SIO1, "sio", IRQMBK_edge_0_to_1);
    IRQ_multiplexer.setup_irq(IRQ_SPU, "spu", IRQMBK_edge_0_to_1);
    IRQ_multiplexer.setup_irq(IRQ_PIOLightpen, "lightpen_pio_dtl", IRQMBK_edge_0_to_1);
}


void core::present_screen() {
    u32 *lineptr;
    u32 VRAM_x_stride = gpu.io.GPUSTAT.display_area_24bit ? 3 : 2;
    u32 hwidth = gpu.display_area.width > 640 ? 640 : gpu.display_area.width;
    u32 vheight = gpu.display_area.height > PS1_MAX_LINES ? PS1_MAX_LINES : gpu.display_area.height;

    u32 canvas = gpu.io.GPUSTAT.video_mode_PAL ? (vheight <= 256 ? 256 : 288)
                                               : (vheight <= 224 ? 224 : 240);
    if (canvas < vheight) canvas = vheight;
    u32 out_height = canvas * 2;
    if (out_height > PS1_MAX_OUTPUT_LINES) { out_height = PS1_MAX_OUTPUT_LINES; canvas = out_height >> 1; }
    out_height &= ~1u;
    if (vheight > canvas) vheight = canvas;

    gpu.display->cur_output_width = hwidth;
    gpu.display->cur_output_height = out_height;

    if (gpu.io.GPUSTAT.interlacing) {
        gpu.display->cur_output_interlaced = 1;
        for (u32 field = 0; field < 2; field++) {
            u32 *fbuf = static_cast<u32 *>(gpu.display->output[field]);
            for (u32 sy = 0; sy < vheight; sy++) {
                lineptr = fbuf + (sy * 640);
                u32 source_y = gpu.io.GPUSTAT.vres ? ((sy << 1) | field) : sy;
                u32 VRAM_addr = ((gpu.display_area.y1 + source_y) * 2048) + (gpu.display_area.x1 * 2);
                for (u32 sx = 0; sx < hwidth; sx++) {
                    if (gpu.io.GPUSTAT.display_area_24bit) {
                        *lineptr = (cR32(gpu.VRAM, VRAM_addr) & 0xFFFFFF) | 0xFF000000;
                    }
                    else {
                        *lineptr = ps1_to_screen(cR16(gpu.VRAM, VRAM_addr));
                    }
                    lineptr++;
                    VRAM_addr += VRAM_x_stride;
                }
            }
            if (canvas > vheight)
                memset(fbuf + (vheight * 640), 0, (canvas - vheight) * 640 * 4);
        }
    }
    else {
        gpu.display->cur_output_interlaced = 0;
        for (u32 sy = 0; sy < vheight; sy++) {
            u32 VRAM_addr = ((gpu.display_area.y1 + sy) * 2048) + (gpu.display_area.x1 * 2);
            u32 colors[640];
            for (u32 sx = 0; sx < hwidth; sx++) {
                if (gpu.io.GPUSTAT.display_area_24bit) {
                    colors[sx] = (cR32(gpu.VRAM, VRAM_addr) & 0xFFFFFF) | 0xFF000000;
                }
                else {
                    colors[sx] = ps1_to_screen(cR16(gpu.VRAM, VRAM_addr));
                }
                VRAM_addr += VRAM_x_stride;
            }

            lineptr = gpu.cur_output + ((sy * 2) * 640);
            memcpy(lineptr, colors, hwidth * 4);
            memcpy(lineptr + 640, colors, hwidth * 4);
        }
        if (out_height > vheight * 2)
            memset(gpu.cur_output + (vheight * 2 * 640), 0, (out_height - vheight * 2) * 640 * 4);

        gpu.display->active_draw_buffer ^= 1;
        gpu.cur_output = static_cast<u32 *>(gpu.display->output[gpu.display->active_draw_buffer]);
    }
}

void core::prepare_output_frame() {
}


void core::gpu_capture_set(bool on)
{
    gpu_cap.enabled = on;
    if (on) {
        gpu_cap.have_baseline = false;
        gpu_cap.inflight.clear();
        gpu_cap.vblanks_since = 0;
    }
}

static inline void gpu_snapshot_baseline(std::vector<u8> &dst, GPU::core &gpu)
{
    dst.resize(sizeof(GPU::core));
    memcpy(dst.data(), static_cast<const void *>(&gpu), sizeof(GPU::core));
}

void core::gpu_capture_finalize(bool flip_aligned)
{
    gpu_cap.vblanks_since = 0;
    if (!gpu_cap.have_baseline) {
        gpu_snapshot_baseline(gpu_cap.baseline, gpu);
        gpu_cap.have_baseline = true;
        gpu_cap.inflight.clear();
        return;
    }
    GPU_FRAME_CAPTURE &slot = gpu_cap.ring[gpu_cap.ring_head];
    slot.baseline.swap(gpu_cap.baseline);
    slot.words.swap(gpu_cap.inflight);
    slot.seq = ++gpu_cap.seq_ctr;
    slot.flip_aligned = flip_aligned;
    slot.valid = true;
    gpu_cap.ring_head = (gpu_cap.ring_head + 1) % GPU_CAP_RING;
    if (gpu_cap.ring_count < GPU_CAP_RING) gpu_cap.ring_count++;

#ifdef PS1_RENDER_SELFCHECK
    if (gpu_replay_capture(slot, false)) {
        static u64 rn = 0; rn++;
        if (memcmp(gpu_cap.inspect->VRAM, gpu.VRAM, sizeof(gpu.VRAM)) != 0) {
            u32 first = 0xFFFFFFFF, ndiff = 0;
            for (u32 i = 0; i < sizeof(gpu.VRAM); i++)
                if (gpu_cap.inspect->VRAM[i] != gpu.VRAM[i]) { if (first == 0xFFFFFFFF) first = i; ndiff++; }
            printf("\n[PS1_RENDER_SELFCHECK] render %llu DIVERGE: %u bytes first@0x%05x "
                   "(live=%02x replay=%02x) words=%zu %s", (unsigned long long)rn, ndiff, first,
                   gpu.VRAM[first], gpu_cap.inspect->VRAM[first], slot.words.size(),
                   flip_aligned ? "flip" : "vblank");
        } else {
            printf("\n[PS1_RENDER_SELFCHECK] render %llu OK (%zu words, %s)",
                   (unsigned long long)rn, slot.words.size(), flip_aligned ? "flip" : "vblank");
        }
    }
#endif

    gpu_snapshot_baseline(gpu_cap.baseline, gpu);
    gpu_cap.inflight.clear();
}

void core::gpu_capture_on_flip(u32 disp_x, u32 disp_y)
{
    if (!gpu_cap.enabled || !gpu.inspect_mode) return;
    if (disp_x == gpu_cap.last_disp_x && disp_y == gpu_cap.last_disp_y) return;
    gpu_cap.last_disp_x = disp_x; gpu_cap.last_disp_y = disp_y;
    gpu_capture_finalize(true);
}

void core::break_on_flip()
{
    const u32 display_start = gpu.display_vram_x_start | (gpu.display_vram_y_start << 10);
    const bool flipped = display_start != vblank_display_start;
    vblank_display_start = display_start;
    if (flipped && ::dbg.break_on_render) {
        ::dbg.break_on_render = false;
        ::dbg.do_break = true;
    }
}

void core::gpu_capture_on_new_frame()
{
    if (!gpu_cap.enabled || !gpu.inspect_mode) return;
    gpu_cap.vblanks_since++;
    if (gpu_cap.vblanks_since >= 3 && !gpu_cap.inflight.empty())
        gpu_capture_finalize(false);
}

core::GPU_FRAME_CAPTURE *core::gpu_cap_selected()
{
    if (gpu_cap.ring_count == 0) return nullptr;
    u32 idx;
    if (gpu_cap.inspect_sel < 0) {
        idx = (gpu_cap.ring_head + GPU_CAP_RING - 1) % GPU_CAP_RING;
    } else {
        u32 oldest = (gpu_cap.ring_head + GPU_CAP_RING - gpu_cap.ring_count) % GPU_CAP_RING;
        u32 s = static_cast<u32>(gpu_cap.inspect_sel); if (s >= gpu_cap.ring_count) s = gpu_cap.ring_count - 1;
        idx = (oldest + s) % GPU_CAP_RING;
    }
    GPU_FRAME_CAPTURE &c = gpu_cap.ring[idx];
    return c.valid ? &c : nullptr;
}

bool core::gpu_replay_capture(GPU_FRAME_CAPTURE &cap, bool build_rec)
{
    if (!cap.valid) return false;
    if (!gpu_cap.inspect) gpu_cap.inspect = new GPU::core(this);
    if (!gpu_cap.draw_tag) gpu_cap.draw_tag = static_cast<u32 *>(malloc(1024 * 512 * sizeof(u32)));

    GPU::core *ins = gpu_cap.inspect;
    memcpy(static_cast<void *>(ins), cap.baseline.data(), sizeof(GPU::core));
    ins->is_replay = true;
    ins->dbg_attr = false;
    ins->bus = this;
    ins->draw_tag = gpu_cap.draw_tag;
    ins->cur_cmd_index = 0;
    if (build_rec) { gpu_cap.rec.clear(); ins->rec = &gpu_cap.rec; } else ins->rec = nullptr;
    ins->disabled = gpu_cap.disabled.empty() ? nullptr : gpu_cap.disabled.data();
    ins->disabled_n = static_cast<u32>(gpu_cap.disabled.size());
    ins->select_inspect(true);
    memset(gpu_cap.draw_tag, 0xFF, 1024 * 512 * sizeof(u32));

    for (u32 k = 0; k < cap.words.size(); k++) { ins->replay_word_pos = k; ins->write_gp0(cap.words[k]); }
    ins->rec = nullptr;
    return true;
}

bool core::gpu_replay_inspect()
{
    GPU_FRAME_CAPTURE *cap = gpu_cap_selected();
    if (!cap) return false;
    return gpu_replay_capture(*cap, true);
}

u32 core::finish_frame()
{
#ifdef LYCODER
    //dbg_enable_trace();
#endif

    if (::dbg.do_debug && dbg.waveforms2.main_cache != nullptr) {
        using namespace debug::waveform2;
        const u64 now = clock.master_cycle_count;
        const f64 cyc = audio.cycles_per_frame;

        // nosolo = true when no cd/reverb channel is in solo ... all channels play
        bool any_solo = false;
        if (dbg.waveforms2.cd.chan_cache[0] && dbg.waveforms2.cd.chan_cache[0]->ch_output_solo) any_solo = true;
        for (u32 i = 0; i < 4; i++)
            if (dbg.waveforms2.reverb.chan_cache[i] && dbg.waveforms2.reverb.chan_cache[i]->ch_output_solo) any_solo = true;
        audio.nosolo = !any_solo;

        wf_setup(dbg.waveforms2.main_cache, cyc);
        for (u32 i = 0; i < 24; i++) wf_setup(dbg.waveforms2.channels.chan_cache[i], cyc);
        wf_setup(dbg.waveforms2.cd.chan_cache[0], cyc);
        for (u32 i = 0; i < 4; i++) wf_setup(dbg.waveforms2.reverb.chan_cache[i], cyc);

        if (wf_cadence(dbg.waveforms2.main_cache, cyc, now, audio.master_cycles_per_max_sample, audio.next_sample_cycle_max))
            scheduler.only_add_abs(static_cast<i64>(audio.next_sample_cycle_max), 0, this, &sample_audio_debug_max,
                nullptr, scheduler_identity(*this, PSCB_debug_audio_max));
        if (wf_cadence(dbg.waveforms2.cd.chan_cache[0], cyc, now, audio.master_cycles_per_med_sample, audio.next_sample_cycle_med))
            scheduler.only_add_abs(static_cast<i64>(audio.next_sample_cycle_med), 0, this, &sample_audio_debug_med,
                nullptr, scheduler_identity(*this, PSCB_debug_audio_med));
        if (wf_cadence(dbg.waveforms2.channels.chan_cache[0], cyc, now, audio.master_cycles_per_min_sample, audio.next_sample_cycle_min))
            scheduler.only_add_abs(static_cast<i64>(audio.next_sample_cycle_min), 0, this, &sample_audio_debug_min,
                nullptr, scheduler_identity(*this, PSCB_debug_audio_min));
    }

    u64 old_clock = clock.master_cycle_count;
    //scheduler.run_for_cycles(clock.cycles_left_this_frame);
    select_debug_handlers(::dbg.do_debug);
    gpu.select_inspect(gpu.dbg_attr || gpu_cap.enabled);
    if (::dbg.do_debug) scheduler.run_til_tag<true>(2);
    else scheduler.run_til_tag<false>(2);
    u64 diff = clock.master_cycle_count - old_clock;
    clock.cycles_left_this_frame -= diff;

    if (::dbg.do_break) present_screen(); // stopped mid-frame: show VRAM as it is now
    return 0;
}

void core::option_changed(const char *key, i32 value) {}

void core::play()
{
}

void PS1J_pause()
{
}

void PS1J_stop()
{
}

void core::get_framevars(framevars &out)
{
    out.master_frame = clock.master_frame;
    out.x = 0;
    out.scanline = clock.crt.y;
    out.master_cycle = clock.master_cycle_count;
}

void core::skip_BIOS()
{
}

void core::sideload_EXE(BUF *w)
{
    printf("\nSIDELOADING EXE!");
    u8 *r = static_cast<u8 *>(w->ptr);
    if ((r[0] == 80) && (r[1] == 83) && (r[2] == 45) &&
        (r[3] == 88) && (r[4] == 32) && (r[5] == 69) &&
        (r[6] == 88) && (r[7] == 69)) {
        printf("\nOK EXE!");
        u32 initial_pc = cR32(r, 0x10);
        u32 initial_gp = cR32(r, 0x14);
        u32 load_addr = cR32(r, 0x18);
        u32 file_size = cR32(r, 0x1C);
        u32 memfill_start = cR32(r, 0x28);
        u32 memfill_size = cR32(r, 0x2C);
        u32 initial_sp_base = cR32(r, 0x30);
        u32 initial_sp_offset = cR32(r, 0x34);
        BIOS_patch_reset();

        if (file_size >= 4) {
            u32 address_read = 0x800;
            u32 address_write = load_addr & 0x1FFFFF;
            //printf("\nWrite %d bytes from %08x to %08x", file_size, address_write, address_write+file_size);
            for (u32 i = 0; i < file_size; i += 4) {
                u32 data = cR32(r, address_read);
                cW32(mem.MRAM, address_write, data);
                address_read += 4;
                address_write += 4;
            }
        }

        // PC has to  e done first because we can't load it in thedelay slot?
        BIOS_patch(0x6FF0, 0x3C080000 | (initial_pc >> 16));
        BIOS_patch(0x6FF4, 0x35080000 | (initial_pc & 0xFFFF));
        //printf("\nInitial PC: %08x", initial_pc);
        BIOS_patch(0x6FF8, 0x3C1C0000 | (initial_gp >> 16));
        BIOS_patch(0x6FFC, 0x379C0000 | (initial_gp & 0xFFFF));

        u32 r_sp = initial_sp_base + initial_sp_offset;
        if (r_sp != 0) {
            BIOS_patch(0x7000, 0x3C1D0000 | (r_sp >> 16));
            BIOS_patch(0x7004, 0x37BD0000 | (r_sp & 0xFFFF)); // ori $sp, $sp, (r_sp & 0xFFFF)
        } else {
            BIOS_patch(0x7000, 0); // NOP
            BIOS_patch(0x7004, 0); // NOP
        }

        u32 r_fp = r_sp;
        if (r_fp != 0) {
            BIOS_patch(0x7008, 0x3C1E0000 | (r_fp >> 16));
            BIOS_patch(0x700C, 0x01000008);
            BIOS_patch(0x7010, 0x37DE0000 | (r_fp & 0xFFFF)); // // ori $fp, $fp, (r_fp & 0xFFFF)
        } else {
            BIOS_patch(0x7008, 0);
            BIOS_patch(0x700C, 0x01000008);
            BIOS_patch(0x7010, 0); // // nop
        }
        printf("\nBIOS patched!");
    }
    else {
        printf("\nNOT OK EXE!");
    }
}

void core::register_scheduler_callbacks()
{
    scheduler.register_callback(scheduler_identity(*this, PSCB_sample_audio), this, &sch_sample_audio,
        &sch_sample_audio, nullptr);
    scheduler.register_callback(scheduler_identity(*this, PSCB_debug_audio_max), this, &sample_audio_debug_max,
        &sample_audio_debug_max, nullptr);
    scheduler.register_callback(scheduler_identity(*this, PSCB_debug_audio_med), this, &sample_audio_debug_med,
        &sample_audio_debug_med, nullptr);
    scheduler.register_callback(scheduler_identity(*this, PSCB_debug_audio_min), this, &sample_audio_debug_min,
        &sample_audio_debug_min, nullptr);
    scheduler.register_callback(scheduler_identity(*this, PSCB_vblank), this, &vblank, &vblank, nullptr);
    scheduler.register_callback(scheduler_identity(*this, PSCB_hblank), this, &hblank, &hblank, nullptr);
    scheduler.register_callback(scheduler_identity(*this, PSCB_frame), this, &do_next_scheduled_frame,
        &do_next_scheduled_frame, nullptr);
    reg_timer_cbs(this, scheduler);
    ps1_reg_dma(this, scheduler);
    ps1_reg_mdec(this, scheduler);
    ps1_reg_spu(this, scheduler);
    ps1_reg_cdrom(this, scheduler);
    ps1_reg_sio(this, scheduler);
}

void core::reset()
{
    cpu.reset();
    dma.reset();
    spu.reset();
    io.cached_isolated = false;

    gpu.reset();
    clock.reset();
    for (auto &t : timers) {
        t.reset();
    }
    scheduler.clear();
    register_scheduler_callbacks();
    clock.cycles_left_this_frame = 0;
    schedule_frame(0, 1); // Schedule first frame

    //printf("\nPS1 reset!");
    memset(mem.MRAM, 0, sizeof(mem.MRAM));
    if (sideloaded.size > 0) {
        sideload_EXE(&sideloaded);
        //amidog_print_console();
    }

    cdrom.open_drive();

#ifdef PS1_RENDER_SELFCHECK
    gpu_capture_set(true);
#endif
}

void core::sample_audio()
{
    if (audio.master_cycles_per_audio_sample == 0)
        audio.master_cycles_per_audio_sample = static_cast<f64>(clock.timing.cpu.hz) / SPU_SAMPLE_RATE;

    audio.cycles++;
    spu.cycle();

    if (audio.output_ring) {
        audio.output_ring->push(i16_to_float(spu.sample_l), i16_to_float(spu.sample_r));
    }

    audio.next_sample_cycle += audio.master_cycles_per_audio_sample;
    scheduler.only_add_abs(static_cast<i64>(audio.next_sample_cycle), 0, this, &sch_sample_audio, nullptr,
        scheduler_identity(*this, PSCB_sample_audio));
}

u32 core::finish_scanline()
{
    printf("\nNOT SUPPORT SCANLINE ADVANCE");
    return 0;
}


u32 core::step_master(u32 howmany)
{
    cycles_left = 0;
    select_debug_handlers(::dbg.do_debug);
    gpu.select_inspect(gpu.dbg_attr || gpu_cap.enabled);
    scheduler.run_for_cycles(howmany);
    return 0;
}

void core::load_BIOS(multi_file_set &mfs)
{
    if (mfs.files[0].buf.size != (512 * 1024)) {
        printf("\nbad BIOS!");
        return;
    }
    memcpy(mem.BIOS, mfs.files[0].buf.ptr, 512 * 1024);
    memcpy(mem.BIOS_unpatched, mfs.files[0].buf.ptr, 512 * 1024);
    printf("\nLOADED BIOS!");
}

static void setup_crt(JSM_DISPLAY *d)
{
    d->kind = jsm::CRT;
    d->enabled = true;

    d->fps = 60;
    // removed: d->fps_override_hint = 60;
    // 240x160, but 308x228 with v and h blanks

    d->pixelometry.cols.left_hblank = 0;
    d->pixelometry.cols.visible = 640;
    d->pixelometry.cols.max_visible = 640;
    d->pixelometry.cols.right_hblank = 0;
    d->pixelometry.offset.x = 0;

    d->pixelometry.rows.top_vblank = 0;
    d->pixelometry.rows.visible = PS1_MAX_OUTPUT_LINES;
    d->pixelometry.rows.max_visible = PS1_MAX_OUTPUT_LINES;
    d->pixelometry.rows.bottom_vblank = 0;
    d->pixelometry.offset.y = 0;

    d->geometry.physical_aspect_ratio.width = 4;
    d->geometry.physical_aspect_ratio.height = 3;
    d->geometry.native_reference.width = 640;
    d->geometry.native_reference.height = 480;

    d->pixelometry.overscan.left = d->pixelometry.overscan.right = 0;
    d->pixelometry.overscan.top = d->pixelometry.overscan.bottom = 0;
}
/*
    void (*insert_disc)(jsm_system *ptr, physical_io_device &pio, multi_file_set& mfs){};
    void (*remove_disc)(jsm_system *ptr){};
    void (*close_drive)(jsm_system *ptr){};
    void (*open_drive)(jsm_system *ptr){};
*/

void IO_insert_disc(jsm_system *ptr, physical_io_device &pio, multi_file_set &mfs) {
    auto *th = static_cast<core *>(ptr);
    th->cdrom.insert_disc(mfs);
}

static void IO_load_program(jsm_system *system, multi_file_set &mfs, physical_io_device &) {
    static_cast<core *>(system)->sideload(mfs);
}

void IO_remove_disc(jsm_system *ptr) {
    auto *th = static_cast<core *>(ptr);
    th->cdrom.remove_disc();
}

void IO_close_drive(jsm_system *ptr) {
    auto *th = static_cast<core *>(ptr);
    th->cdrom.close_drive();
}

void IO_open_drive(jsm_system *ptr) {
    auto *th = static_cast<core *>(ptr);
    th->cdrom.open_drive();
}

void core::setup_cdrom() {
    printf("\nSETTING UP CDROM!");
    pios.optical_drive.init(HID_DISC_DRIVE, true, true, true, false);
    pios.optical_drive.disc_drive.mechanism = DDM_tray;
    cdrom.pio_ptr.bind(pios.optical_drive);
    cdrom.dd = &pios.optical_drive.disc_drive;
    cdrom.dd->open_drive = &IO_open_drive;
    cdrom.dd->remove_disc = &IO_remove_disc;
    cdrom.dd->insert_disc = &IO_insert_disc;
    cdrom.dd->close_drive = &IO_close_drive;
}

void core::setup_audio()
{
    pios.audio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    JSM_AUDIO_CHANNEL *chan = &pios.audio.audio_channel;
    chan->sample_rate = 44100;
    chan->left = chan->right = 1;
    chan->num = 2;
    chan->low_pass_filter = 22050;
}


void core::describe_io()
{
    if (jsm.described_inputs) return;
    jsm.described_inputs = true;

    pios.chassis.init(HID_CHASSIS, true, true, true, true);
    HID_digital_button *b = &pios.chassis.chassis.digital_buttons.emplace_back();
    snprintf(b->name, sizeof(b->name), "Power");
    b->state = 1;
    b->common_id = DBCID_ch_power;
    b = &pios.chassis.chassis.digital_buttons.emplace_back();
    snprintf(b->name, sizeof(b->name), "Reset");
    b->common_id = DBCID_ch_reset;

    pios.program_loader.init(HID_CART_PORT, true, true, true, false);
    pios.program_loader.cartridge_port.load_cart = &IO_load_program;

    pios.display.init(HID_DISPLAY, true, true, false, true);
    pios.display.display.allocate_output(0, 640 * PS1_MAX_OUTPUT_LINES * 4);
    pios.display.display.allocate_output(1, 640 * PS1_MAX_OUTPUT_LINES * 4);
    pios.display.display.clear_outputs();
    pios.display.display.output_debug_metadata[0] = nullptr;
    pios.display.display.output_debug_metadata[1] = nullptr;
    setup_crt(&pios.display.display);
    pios.display.display.fps = clock.timing.fps;
    pios.display.display.active_draw_buffer = 0;
    gpu.display_ptr.bind(pios.display);
    gpu.cur_output = static_cast<u32 *>(pios.display.display.output[0]);

    setup_audio();
    setup_cdrom();

    gpu.display = &pios.display.display;
}

bool core::populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) {
    scheduler_device_id = root_device_id;
    hardware_catalog &catalog = get_hardware_catalog();
    const device_type_description *controller_type = catalog.find_device_type({"playstation.digital_controller"});
    const device_type_description *analog_controller_type = catalog.find_device_type({"playstation.analog_controller"});
    const device_type_description *memory_card_type = catalog.find_device_type({"playstation.memory_card"});
    if (!controller_type || !analog_controller_type || !memory_card_type) {
        error.kind = SEK_unknown_device_type;
        if (!controller_type) error.item_id = "playstation.digital_controller";
        else if (!analog_controller_type)
            error.item_id = "playstation.analog_controller";
        else
            error.item_id = "playstation.memory_card";
        error.message = "PlayStation peripheral type is not registered";
        return false;
    }

    sio0.io.controller1 = nullptr;
    sio0.io.controller2 = nullptr;
    sio0.io.mem1 = nullptr;
    sio0.io.mem2 = nullptr;
    for (u32 index = 0; index < 2; ++index) {
        controller_ports[index].attached = nullptr;
        memory_card_ports[index].attached = nullptr;
    }
    for (u32 index = 0; index < 2; ++index) {
        device_instance *controller = session.create_independent_device(*controller_type, 0, error);
        if (!controller ||
            !session.attach(root_device_id, {index == 0 ? "controller.1" : "controller.2"}, controller->id, {"console"},
                DR_attached, error))
            return false;

        device_instance *memory_card = session.create_independent_device(*memory_card_type, 0, error);
        if (!memory_card ||
            !session.attach(root_device_id, {index == 0 ? "memory_card.1" : "memory_card.2"}, memory_card->id,
                {"console"}, DR_attached, error))
            return false;
    }

    return true;
}

void core::stop() {}
void core::pause() {}
}
