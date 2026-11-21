#include <cstring>
#include <cassert>
#include <algorithm>
#include <cctype>
#include "helpers/hardware_catalog.h"
#include "helpers/hardware_session.h"
#include "commodore64.h"
#include "c64_bus.h"

namespace C64 {

#define TAG_SCANLINE 1
#define TAG_FRAME 2
#define TAG_TOD 3

#define JSM jsm_system* jsm

void core::update_IRQ(u32 device_num, u8 level) {
    const u32 msk = 1 << device_num;
    u32 old = IRQ_F;
    /*static int a = 0;
    if (level && a!=device_num) {
        printf("\nIRQ UP %d", device_num);
    }
    a = device_num;*/
    if (level) IRQ_F |= msk;
    else IRQ_F &= ~msk;
    if (old != IRQ_F) {
        cpu.pins.IRQ = IRQ_F != 0;
    }
}

void core::update_NMI(u32 device_num, u8 level) {
    const u32 msk = 1 << device_num;
    u32 old = NMI_F;
    if (level) NMI_F |= msk;
    else NMI_F &= ~msk;
    if (old != NMI_F) {
        cpu.pins.NMI = NMI_F != 0;
    }

}

void core::set_audio_ring(audio_output_ring *ring) {
    audio.output_ring = ring;
    // SID is not yet implemented; no samples pushed until it is
}

void core::load_prg(multi_file_set &mfs) {
    sideload_data.present = true;
    auto &buf = mfs.files[0].buf;
    auto ptr = static_cast<u8 *>(buf.ptr);
    assert(buf.size > 3);
    sideload_data.addr = static_cast<u16>(ptr[0]);
    sideload_data.addr |= static_cast<u16>(ptr[1]) << 8;
    assert((sideload_data.addr + (buf.size - 2)) < 65536);
    sideload_data.buf.allocate(buf.size - 2);
    ptr += 2;
    memcpy(sideload_data.buf.ptr, ptr, buf.size - 2);

    printf("\nPRG file to %04x (%ld bytes) prepared", sideload_data.addr, buf.size - 2);
}

void core::sideload(multi_file_set &mfs) {
    // if ends with .prg,
    // 2 little-endian bytes indicating address, then the program load
    // don't skip boot!?!?
    sideload_data.present = false;
    char *s = mfs.files[0].name;
    if (ends_with(s, ".prg")) {
        load_prg(mfs);
    }
    else {
        printf("\nUnsupported C64 sideload file: %s", s);
    }

}

void core::runtime_sideload(multi_file_set &mfs)
{
    sideload(mfs);
    complete_sideload();
}

u32 read_trace_m6502(void *ptr, u32 addr) {
    return static_cast<core *>(ptr)->mem.read_main_bus(addr, 0, 0);
}

static void populate_opts(core *th) {
    debugger_widgets_add_button(th->opts, "Load selected file", 1, 0);
}

void core::complete_sideload() {
    if (sideload_data.present) {
        memcpy(mem.RAM + sideload_data.addr, sideload_data.buf.ptr, sideload_data.buf.size);
        sideload_data.present = false;
        printf("\nSIDELOAD COMPLETE!");
    }
}

bool core::prepare_testbench() {
    testbench = {};
    if (!sideload_data.buf.ptr || sideload_data.buf.size == 0
        || sideload_data.buf.size > 65536U - sideload_data.addr) {
        printf("\nC64 testbench: no PRG is loaded");
        return false;
    }

    u16 entry = sideload_data.addr;
    u16 basic_end = 0;
    if (entry == 0x0801) {
        const auto *data = static_cast<const u8 *>(sideload_data.buf.ptr);
        const size_t limit = std::min<size_t>(sideload_data.buf.size, 256);
        bool found_sys = false;
        for (size_t i = 4; i < limit && data[i] != 0; ++i) {
            if (data[i] != 0x9E) continue; // tokenized BASIC SYS
            ++i;
            while (i < limit && data[i] == ' ') ++i;
            u32 parsed = 0;
            bool have_digit = false;
            while (i < limit && std::isdigit(data[i])) {
                have_digit = true;
                parsed = parsed * 10 + static_cast<u32>(data[i] - '0');
                ++i;
            }
            if (have_digit && parsed <= 0xFFFF) {
                entry = static_cast<u16>(parsed);
                found_sys = true;
            } else {
                // Position-independent BASIC programs using SYS PEEK(43)+256*PEEK(44)+offset.
                // Token $C2 is PEEK; the final decimal literal is the offset from BASIC start.
                bool saw_peek = false;
                u32 last_number = 0;
                bool have_number = false;
                while (i < limit && data[i] != 0) {
                    saw_peek |= data[i] == 0xC2;
                    if (!std::isdigit(data[i])) {
                        ++i;
                        continue;
                    }
                    u32 number = 0;
                    while (i < limit && std::isdigit(data[i])) {
                        number = number * 10 + static_cast<u32>(data[i] - '0');
                        ++i;
                    }
                    last_number = number;
                    have_number = true;
                }
                const u32 computed = static_cast<u32>(sideload_data.addr) + last_number;
                if (saw_peek && have_number && computed <= 0xFFFF) {
                    entry = static_cast<u16>(computed);
                    found_sys = true;
                }
            }
            break;
        }
        if (!found_sys) {
            const size_t size = sideload_data.buf.size;
            size_t offset = 0;
            while (offset + 2 <= size) {
                const u16 next = data[offset] | (static_cast<u16>(data[offset + 1]) << 8);
                if (next == 0) {
                    if (offset != 0 && 0x0801U + offset + 2 < 0xa000) {
                        basic_end = static_cast<u16>(0x0801U + offset + 2);
                    }
                    break;
                }
                if (next < 0x0801U + offset + 5 || next >= 0xa000) break;
                const size_t next_offset = next - 0x0801U;
                if (next_offset + 2 > size || data[next_offset - 1] != 0) break;
                bool premature_end = false;
                for (size_t i = offset + 4; i + 1 < next_offset; ++i) {
                    premature_end |= data[i] == 0;
                }
                if (premature_end) break;
                offset = next_offset;
            }
            if (!basic_end) {
                printf("\nC64 testbench: PRG has no SYS entry or valid BASIC program");
                return false;
            }
            if (mem.RAM[0x2b] != 1 || mem.RAM[0x2c] != 8
                || mem.RAM[0x37] != 0 || mem.RAM[0x38] != 0xa0) {
                printf("\nC64 testbench: BASIC is not initialized; increase warm-up frames");
                return false;
            }
        }
    }

    // Power-on and KERNAL startup may alter the BASIC program area.
    memcpy(mem.RAM + sideload_data.addr, sideload_data.buf.ptr, sideload_data.buf.size);
    if (basic_end) {
        for (const u16 address : {0x2d, 0x2f, 0x31}) {
            mem.RAM[address] = static_cast<u8>(basic_end);
            mem.RAM[address + 1] = static_cast<u8>(basic_end >> 8);
        }
        memcpy(mem.RAM + 0x277, "RUN\r", 4);
        mem.RAM[0xc6] = 4;
        printf("\nC64 testbench: BASIC RUN, end $%04x", basic_end);
        return true;
    }
    // RUN/SYS leave KERNAL input mode with cursor blinking disabled; the IRQ cursor
    // flips bit 7 in screen-memory.
    mem.RAM[0xcc] = 1; // BLNSW: nonzero disables cursor flashing
    cpu.force_jump(entry);
    printf("\nC64 testbench: entry $%04x", entry);
    return true;
}

bool core::get_testbench_result(u8 &result) const {
    if (!testbench.result_written) return false;
    result = testbench.result;
    return true;
}

static void read_opts(core *th)
{
    debugger_widget &w = th->opts.at(0);
    if (w.button.value) th->complete_sideload();
}


}

jsm_system *Commodore64_new(jsm::systems in_kind, bool light_pen)
{
    auto *th = new C64::core(in_kind == jsm::systems::COMMODORE64_PAL ? jsm::regions::EUROPE : jsm::regions::USA);
    th->light_pen_enabled = light_pen;
    C64::populate_opts(th);

    snprintf(th->label, sizeof(th->label), "Commodore 64");

    jsm_debug_read_trace dt;
    dt.read_trace = &C64::read_trace_m6502;
    dt.ptr = static_cast<void *>(th);
    th->cpu.setup_tracing(&dt, &th->master_clock);
    return th;
}

namespace C64 {

void C64_delete(JSM) {
    auto *th = dynamic_cast<core *>(jsm);
    delete th;
}

static void sample_audio_debug_max(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);

    debug_waveform *dw = &th->dbg.waveforms.main.get();
    if (dw->user.buf_pos < dw->samples_requested) {
        static_cast<f32 *>(dw->buf.ptr)[dw->user.buf_pos] = th->sid.output.level;
        dw->user.buf_pos++;
    }

    th->audio.next_sample_cycle_max += th->audio.master_cycles_per_max_sample;
    //th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_sample_cycle_max), 0, th, &sample_audio_debug_max, nullptr);
}

static void sample_audio_debug_min(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);

    // PSG
    debug_waveform *dw = &th->dbg.waveforms.chan[0].get();
    for (i32 j = 0; j < 3; j++) {
        dw = &th->dbg.waveforms.chan[j].get();
        if (dw->user.buf_pos < dw->samples_requested) {
            static_cast<f32 *>(dw->buf.ptr)[dw->user.buf_pos] = th->sid.sample_channel_debug(3);
            dw->user.buf_pos++;
        }
    }

    th->audio.next_sample_cycle_min += th->audio.master_cycles_per_min_sample;
    //th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_sample_cycle_min), 0, th, &sample_audio_debug_min, nullptr);
}

void core::schedule_first()
{
    // VIC wraps at the start of its next cycle, not at the end of the last.
    const u64 remaining = vic2.timing.line.cycles_per - vic2.hpos / 8 + 1;
    scheduler.only_add_abs_w_tag(scheduler_clock + remaining * 2, 0, this,
                                &core::scanline_boundary, nullptr, TAG_SCANLINE);
    tod_fraction = 0;
    schedule_tod(scheduler_clock);
}

void core::schedule_tod(u64 clock) {
    const u32 hz = region == jsm::regions::EUROPE ? 50 : 60;
    const u32 ticks = vic2.timing.second.cycles_per * 2;
    tod_fraction += ticks % hz;
    const u64 period = ticks / hz + tod_fraction / hz;
    tod_fraction %= hz;
    scheduler.only_add_abs_w_tag(clock + period, 0, this, &core::tod_tick, nullptr, TAG_TOD);
}

void core::tod_tick(void *ptr, u64, u64 clock, u32 jitter) {
    auto &th = *static_cast<core *>(ptr);
    th.cia1.tod_pulse();
    th.cia2.tod_pulse();
    th.schedule_tod(clock - jitter);
}

void core::scanline_boundary(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto &th = *static_cast<core *>(ptr);
    th.scheduler.only_add_abs_w_tag(clock - jitter + th.vic2.timing.line.cycles_per * 2,
                                   0, &th, &core::scanline_boundary, nullptr, TAG_SCANLINE);
}
void core::setup_crt(JSM_DISPLAY &d)
{
    d.kind = jsm::display_kinds::CRT;
    d.enabled = 1;

    d.fps = vic2.timing.second.frames_per;
    // removed: d.fps_override_hint = d.fps;

    d.pixelometry.cols.left_hblank = 0;
    d.pixelometry.cols.visible = vic2.timing.line.pixels_per;
    d.pixelometry.cols.max_visible = vic2.timing.line.pixels_per;
    d.pixelometry.cols.right_hblank = 0;
    d.pixelometry.offset.x = 0;

    d.pixelometry.rows.top_vblank = 0;
    d.pixelometry.rows.visible = vic2.timing.frame.lines_per;
    d.pixelometry.rows.max_visible = vic2.timing.frame.lines_per;
    d.pixelometry.rows.bottom_vblank = 0;
    d.pixelometry.offset.y = 0;

    d.geometry.physical_aspect_ratio.width = 4;
    d.geometry.physical_aspect_ratio.height = 3;

    d.pixelometry.overscan.left = d.pixelometry.overscan.right = 0;
    d.pixelometry.overscan.top = d.pixelometry.overscan.bottom = 0;
}

void core::setup_audio()
{
    physical_io_device &pio = pios.audio;
    pio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    JSM_AUDIO_CHANNEL *chan = &pio.audio_channel;
    chan->num = 1;
    chan->sample_rate = vic2.timing.second.cycles_per;
    chan->low_pass_filter = 20000;
}

/*constexpr u32 C64_keyboard_keymap[66] = {
// shift lock, shift, tab, esc, calt, fn, cmd, right shift

    // alt cr, right fn
    // arrows
    // return
    // pg up/down
    // a-z
    // run stop, ` \ = -
    // *0-9
    // [] ;' ,./
    // backspace
    JK_0, JK_1, JK_2, JK_3, JK_4, JK_5, JK_6, JK_7, JK_8, JK_9,
    //JK_A,
};*/


static void C64IO_load_cart(JSM, multi_file_set &mfs, physical_io_device &which_pio)
{
    auto *c64 = dynamic_cast<core *>(jsm);
    if (mfs.files.empty() || !ends_with(mfs.files[0].name, ".prg")) {
        printf("\nUnsupported C64 program file");
        return;
    }
    c64->runtime_sideload(mfs);
}

static void C64IO_unload_cart(JSM)
{
}


void core::describe_io()
{
    if (jsm.described_inputs) return;
    jsm.described_inputs = true;

    keyboard.setup();

    physical_io_device *chassis = &pios.chassis;
    chassis->init(HID_CHASSIS, 1, 1, 1, 1);

    HID_digital_button *b;
    b = &chassis->chassis.digital_buttons.emplace_back();
    snprintf(b->name, sizeof(b->name), "Power");
    b->state = 1;
    b->common_id = DBCID_ch_power;

    b = &chassis->chassis.digital_buttons.emplace_back();
    b->common_id = DBCID_ch_reset;
    snprintf(b->name, sizeof(b->name), "Reset");
    b->state = 0;

    physical_io_device *d = &pios.program_loader;
    d->init(HID_CART_PORT, 1, 1, 1, 0);
    d->cartridge_port.load_cart = &C64IO_load_cart;
    d->cartridge_port.unload_cart = &C64IO_unload_cart;

    d = &pios.display;
    d->init(HID_DISPLAY, 1, 1, 0, 1);
    d->display.allocate_output(0, vic2.timing.frame.num_pixels);
    d->display.allocate_output(1, vic2.timing.frame.num_pixels);
    d->display.output_debug_metadata[0] = nullptr;
    d->display.output_debug_metadata[1] = nullptr;
    setup_crt(d->display);
    vic2.display_ptr.bind(*d);
    d->display.active_draw_buffer = 0;
    vic2.cur_output = static_cast<u8 *>(d->display.output[0]);
    vic2.line_output = vic2.cur_output;

    setup_audio();

    vic2.display = &vic2.display_ptr.get().display;
    if (light_pen_enabled) {
        auto &pen = pios.light_pen;
        pen.init(HID_TOUCHSCREEN, true, true, true, false);
        pen.touchscreen.params.width = vic2.timing.line.pixels_per;
        pen.touchscreen.params.height = vic2.timing.frame.lines_per;
    }
}

bool core::populate_hardware_session(emulation_session &session, u64 root_id, session_error &error) {
    if (light_pen_enabled) {
        const auto *type = get_hardware_catalog().find_device_type({"c64.light_pen"});
        if (!type) {
            error.kind = SEK_unknown_device_type;
            error.item_id = "c64.light_pen";
            error.message = "C64 light pen type is not registered";
            return false;
        }
        if (!session.add_owned_device(root_id, *type, DO_installed, this, nullptr,
                                      error, {"light_pen"})) return false;
    }
    const device_type_description *joystick_type = get_hardware_catalog().find_device_type({"c64.joystick"});
    if (!joystick_type) {
        error.kind = SEK_unknown_device_type;
        error.item_id = "c64.joystick";
        error.message = "C64 joystick type is not registered";
        return false;
    }
    for (i32 port = 0; port < 2; ++port) {
        device_instance *device = session.create_independent_device(*joystick_type, 0, error);
        if (!device) return false;
        if (!session.attach(root_id, {port == 0 ? "joystick.1" : "joystick.2"}, device->id, {"computer"}, DR_attached,
            error))
            return false;
    }
    return true;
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

void core::get_framevars(framevars &out)
{
    
    out.master_frame = vic2.master_frame;
    out.x = vic2.hpos;
    out.scanline = vic2.vpos;
    out.master_cycle = master_clock;
}

u32 core::finish_frame()
{
    keyboard.new_data = true;
    if (::dbg.do_debug && dbg.waveforms.main.vec != nullptr) {
        const f32 cyc = vic2.timing.frame.cycles_per;

        debug_waveform &main_wf = dbg.waveforms.main.get();
        dbg_wf_setup(main_wf, cyc, sid.ext_enable);
        if (audio.master_cycles_per_max_sample == 0 && main_wf.samples_requested > 0)
            audio.master_cycles_per_max_sample = static_cast<f64>(cyc) / static_cast<f64>(main_wf.samples_requested);

        for (u32 i = 0; i < 3; i++)
            dbg_wf_setup(dbg.waveforms.chan[i].get(), cyc, sid.channels[i].ext_enable);

        debug_waveform &c0 = dbg.waveforms.chan[0].get();
        if (audio.master_cycles_per_min_sample == 0 && c0.samples_requested > 0)
            audio.master_cycles_per_min_sample = static_cast<f64>(cyc) / static_cast<f64>(c0.samples_requested);
    }
    u64 start_frame = vic2.master_frame;
    read_opts(this);
    while (vic2.master_frame == start_frame) {
        finish_scanline();
        if (::dbg.do_break) break;
    }
    return vic2.display->active_draw_buffer;
}

u32 core::finish_scanline()
{
    keyboard.new_data = true;
    if (::dbg.do_debug) scheduler.run_til_tag<true>(TAG_SCANLINE);
    else scheduler.run_til_tag<false>(TAG_SCANLINE);

    return vic2.display->active_draw_buffer;
}

u32 core::step_master(u32 howmany)
{
    keyboard.new_data = true;
    scheduler.run_for_cycles(static_cast<u64>(howmany) * 2);
    return 0;
}

void core::load_BIOS(multi_file_set &mfs) {
    if (mfs.files.size() == 1) { // 1 file. first 8KB BIOS, second 8KB RAM
        assert(mfs.files[0].buf.size == 0x4000);
        mem.load_BASIC(mfs.files[0].buf, 0);
        mem.load_KERNAL(mfs.files[0].buf, 0x2000);
    }
    else {
        if (mfs.files.size() >= 2) {
            printf("\n%ld %ld", mfs.files[0].buf.size, mfs.files[1].buf.size);
            fflush(stdout);
            assert(mfs.files[0].buf.size == 0x2000);
            assert(mfs.files[1].buf.size == 0x2000);
            mem.load_BASIC(mfs.files[0].buf, 0);
            mem.load_KERNAL(mfs.files[1].buf, 0);
        }
        if (mfs.files.size() >= 3) {
            assert(mfs.files[2].buf.size == 0x1000);
            mem.load_CHARGEN(mfs.files[2].buf, 0);
        }
    }
}

}
