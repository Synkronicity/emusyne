#include <cassert>
#include <cstdlib>
#include <cstring>
#include <cstdio>

#include "helpers/hardware_catalog.h"
#include "helpers/hardware_session.h"
#include "sms_gg.h"
#include "sms_gg_clock.h"
#include "sms_gg_io.h"
#include "sms_gg_bus.h"
#include "sms_gg_mapper_sega.h"
#include "sms_gg_vdp.h"
#include "smsgg_debugger.h"
#include "sms_gg_serialize.h"

#define JSM jsm_system* jsm

static float i16_to_float(i16 val)
{
    return ((static_cast<float>(static_cast<i32>(val) + 32768) / 65535.0f) * 2.0f) - 1.0f;
}

u32 SMSGG_CPU_read_trace(void *ptr, u32 addr)
{
    auto* th = static_cast<SMSGG::core *>(ptr);
    return th->main_bus_read(addr, 0);
}

#define MASTER_CYCLES_PER_FRAME 179208
void SMSGG::core::set_audio_ring(audio_output_ring *ring)
{
    audio.output_ring = ring;
    // SN76489 clock divisor: one PSG tick per apu_divisor master cycles.
    // Push one stereo pair each PSG tick so the declared sample_rate is honoured.
    audio.master_cycles_per_audio_sample = static_cast<double>(clock.apu_divisor);
}

jsm_system *SMSGG_new(jsm::systems variant, jsm::regions region) {
    auto* th = new SMSGG::core(variant, region);

    // setup tracing reads
    jsm_debug_read_trace a;
    a.ptr = static_cast<void *>(th);
    a.read_trace = &SMSGG_CPU_read_trace;
    th->cpu.setup_tracing(&a, &th->clock.master_cycles);

    // bus init
    th->io.portA.init(variant, 1);
    th->io.portB.init(variant, 2);
    th->io.integrated_controls.variant = variant;
    if (variant == jsm::systems::GG) {
        const sega_de9_host_context host{&th->clock.master_cycles, th->clock.master_cycles_per_second};
        th->io.integrated_controls.attach(host);
        th->io.integrated_controls.pio.connected = true;
        th->io.integrated_controls.pio.enabled = true;
        th->io.portA.connect(&th->io.integrated_controls, &smsgg_de9_operations);
    }

    th->io.disable = 0;
    th->io.gg_start = 0;

    switch(variant) {
        case jsm::systems::SG1000:
            th->cpu_in = &SMSGG::core::cpu_in_sms1;
            th->cpu_out[0] = &SMSGG::core::cpu_out_sms1<false>;
            th->cpu_out[1] = &SMSGG::core::cpu_out_sms1<true>;
            snprintf(th->label, sizeof(th->label), "Sega Game 1000");
            break;
        case jsm::systems::SMS1:
            th->cpu_in = &SMSGG::core::cpu_in_sms1;
            th->cpu_out[0] = &SMSGG::core::cpu_out_sms1<false>;
            th->cpu_out[1] = &SMSGG::core::cpu_out_sms1<true>;
            snprintf(th->label, sizeof(th->label), "Sega Master System");
            break;
        case jsm::systems::SMS2:
            th->cpu_in = &SMSGG::core::cpu_in_sms1;
            th->cpu_out[0] = &SMSGG::core::cpu_out_sms1<false>;
            th->cpu_out[1] = &SMSGG::core::cpu_out_sms1<true>;
            snprintf(th->label, sizeof(th->label), "Sega Master System II");
            break;
        case jsm::systems::GG:
            th->cpu_in = &SMSGG::core::cpu_in_gg;
            th->cpu_out[0] = &SMSGG::core::cpu_out_sms1<false>;
            th->cpu_out[1] = &SMSGG::core::cpu_out_sms1<true>;
            snprintf(th->label, sizeof(th->label), "Sega Game Gear");
            break;
        default:
            assert(1!=0);
            return nullptr;
    }

    // bus init done
    th->last_frame = 0;

    th->vdp.reset();
    th->sn76489.reset();

    th->described_inputs = 0;

    return th;
}

static void setup_crt_sms(JSM_DISPLAY *d, const SMSGG::CLOCK &clock)
{
    d->kind = jsm::display_kinds::CRT;
    d->enabled = true;

    d->fps = 59.922743;
    if (clock.timing.region == jsm::display_standards::PAL)
        d->fps = clock.master_cycles_per_second / (684.0 * clock.timing.frame_lines);
    //d->fps_override_hint = 60;

    d->pixelometry.cols.left_hblank = 12;
    d->pixelometry.cols.visible = 256;
    d->pixelometry.cols.max_visible = 256;
    d->pixelometry.cols.right_hblank = 74;
    d->pixelometry.offset.x = 0;

    d->pixelometry.rows.top_vblank = 0;
    d->pixelometry.rows.visible = 192;
    d->pixelometry.rows.max_visible = 192;
    d->pixelometry.rows.bottom_vblank = 70;
    d->pixelometry.offset.y = 0;

    d->geometry.physical_aspect_ratio.width = 4;
    d->geometry.physical_aspect_ratio.height = 3;

    d->pixelometry.overscan.left = d->pixelometry.overscan.right = 8;
    d->pixelometry.overscan.top = d->pixelometry.overscan.bottom = 0;
}

void setup_lcd_gg(JSM_DISPLAY *d)
{
    d->kind = jsm::display_kinds::LCD;
    d->enabled = 1;

    d->fps = 59.922751;

    d->pixelometry.cols.left_hblank = 12;
    d->pixelometry.cols.visible = 160;
    d->pixelometry.cols.max_visible = 160;
    d->pixelometry.cols.right_hblank = 74;
    d->pixelometry.offset.x = 0;

    d->pixelometry.rows.top_vblank = 0;
    d->pixelometry.rows.visible = 144;
    d->pixelometry.rows.max_visible = 144;
    d->pixelometry.rows.bottom_vblank = 70;
    d->pixelometry.offset.y = 0;

    d->geometry.physical_aspect_ratio.width = 4; // 69.4mm
    d->geometry.physical_aspect_ratio.height = 3; // 53.24mm

    // displays only the inner 160x144 of 256x192   -96x-48   so -48x-24
    d->pixelometry.overscan.left = d->pixelometry.overscan.right = 48;
    d->pixelometry.overscan.top = d->pixelometry.overscan.bottom = 24;
}

static void setup_audio(physical_io_device &pio, const SMSGG::CLOCK &clock)
{
    pio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    JSM_AUDIO_CHANNEL *chan = &pio.audio_channel;
    // PSG clock = 10.738635 MHz crystal / 48 = 223,721 Hz
    chan->sample_rate = static_cast<u32>(clock.master_cycles_per_second / 48.0);
    chan->low_pass_filter = 16000;
}

static void SMSGGIO_unload_cart(JSM);
static void SMSGGIO_load_cart(JSM, multi_file_set &mfs, physical_io_device &pio);

void SMSGG::core::describe_io()
{
    if (described_inputs) return;
    described_inputs = 1;

    physical_io_device *chassis = &pios.chassis;
    chassis->init(HID_CHASSIS, true, true, true, true);
    HID_digital_button* b = &chassis->chassis.digital_buttons.emplace_back();;
    snprintf(b->name, sizeof(b->name), "Power");
    b->state = 1;
    b->common_id = DBCID_ch_power;

    if (variant != jsm::systems::GG) {
        b = &chassis->chassis.digital_buttons.emplace_back();
        b->common_id = DBCID_ch_reset;
        snprintf(b->name, sizeof(b->name), "Reset");
        b->state = 0;
    }

    io.pause_button = nullptr;

    if (variant != jsm::systems::GG) {
        b = &chassis->chassis.digital_buttons.emplace_back();
        b->common_id = DBCID_ch_pause;
        snprintf(b->name, sizeof(b->name), "Pause");
        b->state = 0;

        io.pause_button = b;
    }

    physical_io_device *d = &pios.cartridge;
    d->init(HID_CART_PORT, true, true, true, false);
    d->cartridge_port.load_cart = &SMSGGIO_load_cart;
    d->cartridge_port.unload_cart = &SMSGGIO_unload_cart;

    d = &pios.display;
    d->init(HID_DISPLAY, true, true, false, true);
    d->display.allocate_output(0, SMSGG_DISPLAY_DRAW_SZ);
    d->display.allocate_output(1, SMSGG_DISPLAY_DRAW_SZ);
    d->display.output_debug_metadata[0] = nullptr;
    d->display.output_debug_metadata[1] = nullptr;
    vdp.display_ptr.bind(*d);
    if (variant == jsm::systems::GG)
        setup_lcd_gg(&d->display);
    else
        setup_crt_sms(&d->display, clock);

    vdp.display = nullptr;
    vdp.cur_output = static_cast<u16 *>(d->display.output[0]);
    d->display.active_draw_buffer = 0;
    setup_audio(pios.audio, clock);

    physical_io_device *pio = &vdp.display_ptr.get();
    vdp.display = &pio->display;
}

bool SMSGG::core::populate_hardware_session(emulation_session &session, u64 root_id, session_error &error) {
    if (variant == jsm::systems::GG) {
        return true;
    }

    const device_type_description *controller_type = get_hardware_catalog().find_device_type({"sega.sms.controller"});
    if (!controller_type) {
        error.kind = SEK_unknown_device_type;
        error.item_id = "sega.sms.controller";
        error.message = "Sega controller type is not registered";
        return false;
    }
    for (i32 port = 0; port < 2; ++port) {
        device_instance *device = session.create_independent_device(*controller_type, 0, error);
        if (!device) return false;
        if (!session.attach(root_id, {port == 0 ? "controller.1" : "controller.2"}, device->id, {"console"},
            DR_attached, error))
            return false;
    }

    return true;
}

void SMSGG::core::get_framevars(framevars &out)
{
    out.master_frame = clock.frames_since_restart;
    out.x = clock.hpos;
    out.scanline = clock.vpos;
}

void SMSGG::core::reset()
{
    cpu.reset();
    vdp.reset();
    mapper.reset();
    sn76489.reset();
    last_frame = 0;
    io.pause_button_down = 0;
}

void SMSGG::core::killall()
{
}

u32 SMSGG::core::finish_frame()
{
    if (::dbg.do_debug && dbg.waveforms.main.vec != nullptr) {
        auto &main_wf = dbg.waveforms.main.get();
        dbg_wf_setup(main_wf, MASTER_CYCLES_PER_FRAME, sn76489.ext_enable);
        if (main_wf.clock_divider == 0) main_wf.clock_divider = main_wf.default_clock_divider;
        clock.apu_divisor = main_wf.clock_divider;
        for (u32 i = 0; i < 3; i++)
            dbg_wf_setup(dbg.waveforms.chan[i].get(), MASTER_CYCLES_PER_FRAME, sn76489.sw[i].ext_enable);
        dbg_wf_setup(dbg.waveforms.chan[3].get(), MASTER_CYCLES_PER_FRAME, sn76489.noise.ext_enable);
    }

    clock.cpu_frame_cycle = 0;
    if (::dbg.do_debug) run_frame<true>();
    else run_frame<false>();
    return vdp.display->active_draw_buffer;
}

template<bool do_debug>
void SMSGG::core::run_frame()
{
    u32 current_frame = clock.frames_since_restart;
    while(current_frame == clock.frames_since_restart) {
        run_scanline<do_debug>();
        if (::dbg.do_break) return;
    }
}

u32 SMSGG::core::finish_scanline()
{
    if (::dbg.do_debug) run_scanline<true>();
    else run_scanline<false>();
    return 0;
}

template<bool do_debug>
void SMSGG::core::run_scanline()
{
    u32 cycles_left = 684 - (clock.hpos * 2);
    run_cycles<do_debug>(cycles_left);
}

template<bool do_debug>
void SMSGG::core::cpu_cycle()
{
    if (cpu.pins.RD) {
        if (cpu.pins.MRQ) {// read ROM/RAM
            cpu.pins.D = main_bus_read(cpu.pins.Addr, 1);
#ifndef LYCODER

                // Z80(    25)r   0006   $18     TCU:1
                //dbg_printf(DBGC_Z80 "\nSMS(%06llu)r   %04x   $%02x         TCU:%d" DBGC_RST, *cpu.trace.cycles, cpu.pins.Addr, cpu.pins.D, cpu.regs.TCU);
                //dbg.traces.add(D_RESOURCE_TYPES.Z80, cpu.trace_cycles, trace_format_read('Z80', Z80_COLOR, cpu.trace_cycles, cpu.pins.Addr, cpu.pins.D, null, cpu.regs.TCU));
            if constexpr (do_debug) dbgloglog(this, SMSGG_CAT_CPU_READ, DBGLS_INFO, "%04x   (read)  %02x", cpu.pins.Addr, cpu.pins.D);
#endif
        } else if (cpu.pins.IO && (cpu.pins.M1 == 0)) { // read IO port
            //RD=1, IO=1, M1=1 means "IRQ ack" so we ignore that here
            cpu.pins.D = (this->*cpu_in)(cpu.pins.Addr, cpu.pins.D, 1);
#ifndef LYCODER
            //if (::dbg.do_debug)
                //dbg_printf(DBGC_Z80 "\nSMS(%06llu)in  %04x   $%02x         TCU:%d" DBGC_RST, *cpu.trace.cycles, cpu.pins.Addr, cpu.pins.D, cpu.regs.TCU);
            if constexpr (do_debug) dbgloglog(this, SMSGG_CAT_CPU_IN, DBGLS_INFO, "%04x   (in)    %02x", cpu.pins.Addr, cpu.pins.D);
#endif
        }
    }
    if (cpu.pins.WR) {
        if (cpu.pins.MRQ) { // write RAM
            if constexpr (do_debug) {
                if (cpu.trace.last_cycle != *cpu.trace.cycles) {
                    //dbg.traces.add(D_RESOURCE_TYPES.Z80, cpu.trace_cycles, trace_format_write('Z80', Z80_COLOR, cpu.trace_cycles, cpu.pins.Addr, cpu.pins.D));
                    cpu.trace.last_cycle = *cpu.trace.cycles;
#ifndef LYCODER
                    //dbg_printf(DBGC_Z80 "\nSMS(%06llu)wr  %04x   $%02x         TCU:%d" DBGC_RST, *cpu.trace.cycles, cpu.pins.Addr, cpu.pins.D, cpu.regs.TCU);
                    dbgloglog(this, SMSGG_CAT_CPU_WRITE, DBGLS_INFO, "%04x   (write) %02x", cpu.pins.Addr, cpu.pins.D);
#endif
                }
            }
            main_bus_write(cpu.pins.Addr, cpu.pins.D);
        } else if (cpu.pins.IO) {
            (this->*cpu_out[do_debug])(cpu.pins.Addr, cpu.pins.D);
#ifndef LYCODER
            //if (::dbg.do_debug)
                //dbg_printf(DBGC_Z80 "\nSMS(%06llu)out %04x   $%02x         TCU:%d" DBGC_RST, *cpu.trace.cycles, cpu.pins.Addr, cpu.pins.D, cpu.regs.TCU);
            if constexpr (do_debug) dbgloglog(this, SMSGG_CAT_CPU_WRITE, DBGLS_INFO, "%04x   (out)   %02x", cpu.pins.Addr, cpu.pins.D);
#endif
        }
    }
    cpu.cycle<do_debug>();
    clock.cpu_frame_cycle += clock.cpu_divisor;
}

void SMSGG::core::notify_NMI(bool level)
{
    cpu.notify_NMI(level);
}

void SMSGG::core::notify_IRQ(bool level)
{
    cpu.notify_IRQ(level);
}

void SMSGG::core::poll_pause()
{
    if (variant == jsm::systems::GG || !io.pause_button) return;

    u32 down = io.pause_button->state != 0;
    if (!io.pause_button_down && down)
        cpu.request_NMI();
    io.pause_button_down = down;
}

void SMSGG::core::sample_audio()
{
    if (audio.output_ring && (clock.master_cycles >= static_cast<u64>(audio.next_sample_cycle))) {
        audio.next_sample_cycle += audio.master_cycles_per_audio_sample;
        i16 s = sn76489.mix_sample(false);
        float fs = i16_to_float(s);
        audio.output_ring->push(fs, fs);
    }
}

void SMSGG::core::debug_audio()
{
    debug_waveform *dw = &dbg.waveforms.main.get();
    if (clock.master_cycles >= dw->user.next_sample_cycle) {
        if (dw->user.buf_pos < dw->samples_requested) {
            dw->user.next_sample_cycle += dw->user.cycle_stride;
            static_cast<float *>(dw->buf.ptr)[dw->user.buf_pos] = i16_to_float(sn76489.mix_sample(true));
            dw->user.buf_pos++;
        }
    }

    dw = &dbg.waveforms.chan[0].get();
    if (clock.master_cycles >= dw->user.next_sample_cycle) {
        for (int j = 0; j < 4; j++) {
            dw = &dbg.waveforms.chan[j].get();
            if (dw->user.buf_pos < dw->samples_requested) {
                dw->user.next_sample_cycle += dw->user.cycle_stride;
                i16 sv = sn76489.sample_channel(j);
                static_cast<float *>(dw->buf.ptr)[dw->user.buf_pos] = i16_to_float(sv * 4);
                dw->user.buf_pos++;
            }
        }
    }
}

u32 SMSGG::core::step_master(u32 howmany) {
    if (::dbg.do_debug) run_cycles<true>(howmany);
    else run_cycles<false>(howmany);
    return 0;
}

template<bool do_debug>
void SMSGG::core::run_cycles(u32 howmany) {
#ifdef LYCODER
    do {
#else
        for (u32 i = 0; i < howmany; i++) {
#endif
        if (clock.frames_since_restart != last_frame) {
            last_frame = clock.frames_since_restart;
            poll_pause();
        }
        clock.cpu_master_clock++;
        clock.vdp_master_clock++;
        clock.apu_master_clock += 1;
        if (clock.cpu_master_clock > clock.cpu_divisor) {
            cpu_cycle<do_debug>();
            clock.cpu_master_clock -= clock.cpu_divisor;
        }
        if (clock.vdp_master_clock > clock.vdp_divisor) {
            vdp.cycle<do_debug>();
            clock.vdp_master_clock -= clock.vdp_divisor;
        }
        if (clock.apu_master_clock > clock.apu_divisor) {
            sn76489.cycle();
            clock.apu_master_clock -= clock.apu_divisor;
        }
        if (clock.frames_since_restart != last_frame) {
            last_frame = clock.frames_since_restart;
            poll_pause();
        }
#ifdef LYCODER
        if (*cpu.trace.cycles > 8000000) break;
#endif
        clock.master_cycles++;

        sample_audio();
        if constexpr (do_debug) {
            debug_audio();
            if (::dbg.do_break) break;
        }
#ifdef LYCODER
    } while (true);
#else
    }
#endif
}

void SMSGG::core::load_BIOS(multi_file_set& mfs) {
    mapper.load_BIOS_from_RAM(mfs.files[0].buf);
}

static void SMSGGIO_unload_cart(JSM)
{

}

static void SMSGGIO_load_cart(JSM, multi_file_set &mfs, physical_io_device &pio) {
    auto *th = dynamic_cast<SMSGG::core *>(jsm);
    th->mapper.load_ROM_from_RAM(mfs.files[0].buf);
    th->reset();
}
