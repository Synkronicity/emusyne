#include <cassert>
#include <cstdlib>
#include <cstdio>

#include "helpers/physical_io.h"
#include "helpers/sys_interface.h"
#include "helpers/debugger/debugger.h"
#include "helpers/hardware_catalog.h"
#include "helpers/hardware_session.h"
#include "component/audio/nes_apu/nes_apu.h"

#include "nes.h"
#include "nes_bus.h"
#include "nes_cart.h"
#include "nes_ppu.h"
#include "nes_cpu.h"
#include "nes_debugger.h"
#include "nes_serialize.h"

namespace NES {

#define JSM jsm_system* jsm

static u32 read_trace(void *ptr, u32 addr)
{
    auto *nes= static_cast<core *>(ptr);
    return nes->CPU_read(addr, 0, 0);
}

#define APU_CYCLES_PER_FRAME  29780

void core::set_audio_ring(audio_output_ring *ring)
{
    audio.output_ring = ring;
    // NES APU clock ~ CPU clock ~ 1,789,773 Hz (one apu_master_clock tick per CPU cycle).
    // Output one sample per APU cycle so the declared sample_rate is matched exactly.
    audio.master_cycles_per_audio_sample = 1.0;
}

}  // namespace NES  -- the global factory below must NOT be inside it (called by new_system)

jsm_system *NES_new(bool pal)
{
    auto *nes = new NES::core();
    nes->apu.master_cycles = &nes->clock.master_clock;
    if (pal) { nes->clock.set_pal(); nes->apu.clocks.frame_seq_period = 8313; }

    jsm_debug_read_trace dt;
    dt.read_trace = &NES::read_trace;
    dt.ptr = static_cast<void *>(nes);

    nes->cpu.cpu.setup_tracing(&dt, &nes->clock.master_clock);
    snprintf(nes->label, sizeof(nes->label), "Nintendo Entertainment System");

    nes->described_inputs = 0;
    nes->cycles_left = 0;
    nes->display_enabled = 1;
    return nes;
}

namespace NES {


void NES_delete(JSM)
{
    auto *nes = static_cast<core *>(jsm);
    if (nes->pios.cartridge.cartridge_port.unload_cart)
        nes->pios.cartridge.cartridge_port.unload_cart(jsm);

    delete nes;
}

static void NESIO_load_cart(JSM, multi_file_set &mfs, physical_io_device &pio) {
    auto *nes = dynamic_cast<core *>(jsm);
    BUF* b = &mfs.files[0].buf;
    if (!nes->cart.load_ROM_from_RAM(static_cast<char *>(b->ptr), b->size)) {
        printf("\nNES: the cartridge image was not loaded");
        return;
    }
    if (!nes->set_which_mapper(nes->cart.header.mapper_number)) {
        printf("\nNES: iNES mapper %u is not supported; the cartridge was not loaded", nes->cart.header.mapper_number);
        return;
    }
    nes->set_cart(pio);
}

static void NESIO_unload_cart(JSM)
{
}

static void setup_crt(JSM_DISPLAY *d, const CLOCK &clock)
{
    d->kind = jsm::display_kinds::CRT;
    d->enabled = 1;

    // master crystal /:
    // NTSC 21477272/ ~60.0988 Hz; PAL 26601712/ ~50.0070 Hz.
    const i32 total_lines = clock.timing.ppu_pre_render + 1;
    d->fps = clock.timing.master_clock_hz / (341.0 * total_lines * clock.timing.ppu_divisor);

    d->pixelometry.cols.left_hblank = 1;
    d->pixelometry.cols.right_hblank = 85;
    d->pixelometry.cols.visible = 256;
    d->pixelometry.cols.max_visible = 256;
    d->pixelometry.offset.x = 1;

    d->pixelometry.rows.top_vblank = 1;
    d->pixelometry.rows.visible = 240;
    d->pixelometry.rows.max_visible = 240;
    d->pixelometry.rows.bottom_vblank = total_lines - 241; // NTSC 21, PAL 71
    d->pixelometry.offset.y = 1;

    //d->geometry.physical_aspect_ratio.width = 4;
    //d->geometry.physical_aspect_ratio.height = 3;
    d->geometry.physical_aspect_ratio.width = 5;
    d->geometry.physical_aspect_ratio.height = 4;

    d->pixelometry.overscan.left = d->pixelometry.overscan.right = d->pixelometry.overscan.top = d->pixelometry.overscan.bottom = 8;
}

void core::setup_audio()
{
    pios.audio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    JSM_AUDIO_CHANNEL *chan = &pios.audio.audio_channel;
    // APU clock ~ CPU clock: NTSC 21477272/12 = 1,789,772 Hz; PAL 26601712/16 = 1,662,607 Hz.
    chan->sample_rate = static_cast<u32>(clock.timing.master_clock_hz / clock.timing.cpu_divisor);
    chan->low_pass_filter = 14000;
}

void core::describe_io()
{
    if (described_inputs) return;
    described_inputs = 1;

    physical_io_device *chassis = &pios.chassis;
    chassis->init(HID_CHASSIS, 1, 1, 1, 1);
    HID_digital_button* b;

    b = &chassis->chassis.digital_buttons.emplace_back();
    snprintf(b->name, sizeof(b->name), "Power");
    b->state = 1;
    b->common_id = DBCID_ch_power;

    b = &chassis->chassis.digital_buttons.emplace_back();
    b->common_id = DBCID_ch_reset;
    snprintf(b->name, sizeof(b->name), "Reset");
    b->state = 0;

    physical_io_device *d = &pios.cartridge;
    d->init(HID_CART_PORT, 1, 1, 1, 0);
    d->cartridge_port.load_cart = &NESIO_load_cart;
    d->cartridge_port.unload_cart = &NESIO_unload_cart;

    d = &pios.display;
    d->init(HID_DISPLAY, 1, 1, 0, 1);
    d->display.allocate_output(0, 256 * 240 * 2);
    d->display.allocate_output(1, 256 * 240 * 2);
    d->display.output_debug_metadata[0] = nullptr;
    d->display.output_debug_metadata[1] = nullptr;
    ppu.display_ptr.bind(pios.display);
    ppu.cur_output = static_cast<u16 *>(d->display.output[0]);
    setup_crt(&d->display, clock);
    d->display.active_draw_buffer = 0;

    setup_audio();
    ppu.display = &ppu.display_ptr.get().display;
}

bool core::populate_hardware_session(emulation_session &session, device_instance_id root_id, session_error &error) {
    hardware_catalog &catalog = get_hardware_catalog();
    const device_type_description *controller_type = catalog.find_device_type({"nes.controller"});
    if (!controller_type) {
        error.kind = SEK_unknown_device_type;
        error.item_id = "nes.controller";
        error.message = "NES controller type is not registered";
        return false;
    }
    device_instance *controllers[2]{};
    for (i32 port = 0; port < 2; port++) {
        controllers[port] = session.create_independent_device(*controller_type, 0, error);
        if (!controllers[port]) return false;
        if (!session.attach(root_id, {port == 0 ? "controller.1" : "controller.2"}, controllers[port]->id, {"console"},
                DR_attached, error))
            return false;
    }

    return true;
}

void core::enable_tracing()
{
    // TODO
    assert(1==0);
}

void core::disable_tracing()
{
    // TODO
    assert(1==0);
}

void core::play()
{
}

void core::pause()
{
}

void core::stop()
{
}

void core::get_framevars(framevars& out)
{
    out.master_frame = clock.master_frame;
    out.x = ppu.line_cycle;
    out.scanline = clock.ppu_y;
}

void core::reset()
{
    clock.reset();
    audio.next_sample_cycle = 0;
    cpu.reset();
    ppu.reset();
    apu.reset();
     do_reset();
}


void core::killall()
{

}

template<bool do_debug>
void core::sample_audio()
{
    clock.apu_master_clock++;
    if (audio.output_ring && (clock.apu_master_clock >= static_cast<u64>(audio.next_sample_cycle))) {
        audio.next_sample_cycle += audio.master_cycles_per_audio_sample;
        float s = apu.mix_sample<false>();
        audio.output_ring->push(s, s);
    }

    if constexpr (!do_debug) return;

    debug_waveform *dw = &dbg.waveforms.main.get();
    if (clock.master_clock >= dw->user.next_sample_cycle) {
        if (dw->user.buf_pos < dw->samples_requested) {
            dw->user.next_sample_cycle += dw->user.cycle_stride;
            static_cast<float *>(dw->buf.ptr)[dw->user.buf_pos] = apu.mix_sample<true>();
            dw->user.buf_pos++;
        }
    }

    dw = &dbg.waveforms.chan[0].get();
    if (clock.master_clock >= dw->user.next_sample_cycle) {
        for (int j = 0; j < 5; j++) {
            dw = &dbg.waveforms.chan[j].get();
            if (dw->user.buf_pos < dw->samples_requested) {
                dw->user.next_sample_cycle += dw->user.cycle_stride;
                float sv = apu.sample_channel(j);
                static_cast<float *>(dw->buf.ptr)[dw->user.buf_pos] = sv;
                dw->user.buf_pos++;
            }
        }
    }
}


u32 core::finish_frame()
{
    if (::dbg.do_debug && dbg.waveforms.main.vec != nullptr) {
        dbg_wf_setup(dbg.waveforms.main.get(), APU_CYCLES_PER_FRAME, apu.ext_enable);
        for (u32 i = 0; i < 4; i++)
            dbg_wf_setup(dbg.waveforms.chan[i].get(), APU_CYCLES_PER_FRAME, apu.channels[i].ext_enable);
        dbg_wf_setup(dbg.waveforms.chan[4].get(), APU_CYCLES_PER_FRAME, apu.dmc.ext_enable);
    }

    if (fake_PRG_RAM.ptr == nullptr && SRAM)
        fake_PRG_RAM.ptr = static_cast<u8 *>(SRAM->data);
    if (::dbg.do_debug) run_frame<true>();
    else run_frame<false>();
    return ppu.display->active_draw_buffer;
}

template<bool do_debug>
void core::run_frame()
{
    u64 current_frame = clock.master_frame;
    while (clock.master_frame == current_frame) {
        run_scanline<do_debug>();
        if (::dbg.do_break) break;
    }
}

u32 core::finish_scanline()
{
    if (::dbg.do_debug) run_scanline<true>();
    else run_scanline<false>();
    return 0;
}

template<bool do_debug>
void core::run_scanline()
{
    i32 cpu_step = static_cast<i32>(clock.timing.cpu_divisor);
    i64 ppu_step = clock.timing.ppu_divisor;
    i32 done = 0;
    i32 start_y = clock.ppu_y;
    while (clock.ppu_y == start_y) {
        clock.master_clock += cpu_step;
        //apu.cycle(clock.master_clock);
        cpu.run_cycle<do_debug>();
        apu.cycle();
        sample_audio<do_debug>();
        if (mapper) mapper->cpu_cycle();
        clock.cpu_frame_cycle++;
        clock.cpu_master_clock += cpu_step;
        i64 ppu_left = static_cast<i64>(clock.master_clock) - static_cast<i64>(clock.ppu_master_clock);
        done = 0;
        while (ppu_left >= ppu_step) {
            ppu_left -= ppu_step;
            done++;
        }
        ppu.cycle<do_debug>(done);
        cycles_left -= cpu_step;
        if constexpr (do_debug) {
            if (::dbg.do_break) break;
        }
    }
}


u32 core::step_master(u32 howmany)
{
    if (::dbg.do_debug) run_master<true>(howmany);
    else run_master<false>(howmany);
    return 0;
}

template<bool do_debug>
void core::run_master(u32 howmany)
{
    cycles_left += howmany;
    i64 cpu_step = clock.timing.cpu_divisor;
    i64 ppu_step = clock.timing.ppu_divisor;
    u32 done = 0;
    while (cycles_left >= cpu_step) {
        //apu.cycle(clock.master_clock);
        clock.master_clock += cpu_step;
        cpu.run_cycle<do_debug>();
        apu.cycle();
        sample_audio<do_debug>();
        if (mapper) mapper->cpu_cycle();
        clock.cpu_frame_cycle++;
        clock.cpu_master_clock += cpu_step;
        i64 ppu_left = static_cast<i64>(clock.master_clock) - static_cast<i64>(clock.ppu_master_clock);
        done = 0;
        while (ppu_left >= ppu_step) {
            ppu_left -= ppu_step;
            done++;
        }
        ppu.cycle<do_debug>(done);
        cycles_left -= cpu_step;
        if (::dbg.do_break) break;
    }
}

/*void core::load_BIOS(multi_file_set* mfs)
{
    printf("\nNES doesn't have a BIOS...?");
}*/

} // namespace NES
