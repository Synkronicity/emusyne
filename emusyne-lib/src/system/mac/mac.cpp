#include <map>
#include <vector>
#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cassert>
#include <cstring>

#include "mac.h"
#include "mac_bus.h"
#include "mac_debugger.h"
#include "mac_input_devices.h"

#include "helpers/int.h"
#include "helpers/hardware_session.h"
#include "helpers/physical_io.h"
#include "helpers/sys_interface.h"

#include "component/cpu/m680x0-fast/m680x0.h"

jsm_system *mac_new(mac::variants variant)
{
    auto* th = new mac::core(variant);
    return th;
}

void mac_delete(jsm_system* jsm)
{
}
namespace mac {
u32 read_trace_m68k(void *ptr, u32 addr, u32 UDS, u32 LDS) {
    auto *th = static_cast<core *>(ptr);
    return th->mainbus_read(addr, UDS, LDS, th->io.cpu.last_read_data, false);
}

bool core::initialize_keyboard(physical_io_device &pio)
{
    pio.init(HID_KEYBOARD, true, true, true, true);
    mac_device::initialize_keyboard(pio.keyboard);
    return true;
}

static void macJ_IO_remove_disc(jsm_system *ptr)
{
}
void macJ_IO_insert_disk(jsm_system *jsm, physical_io_device& pio, multi_file_set& mfs)
{
    printf("\nINSERT DISC");
    auto *th = static_cast<core *>(jsm);
    floppy::mac::DISC &mflpy = th->iwm.my_disks.emplace_back();
    mflpy.load(mfs.files[0].name, mfs.files[0].buf);
    th->iwm.drive[0].disc = &mflpy;
}

void core::setup_crt(JSM_DISPLAY &d)
{
    d.kind = jsm::CRT;
    d.enabled = true;

    d.fps = 60.185;
    // removed: d.fps_override_hint = 60;

    // 704x370 total pixels,
    // 512x342 visible
    d.pixelometry.cols.left_hblank = 0;
    d.pixelometry.cols.visible = 512;
    d.pixelometry.cols.max_visible = 512;
    d.pixelometry.cols.right_hblank = 192;
    d.pixelometry.offset.x = 0;

    d.pixelometry.rows.top_vblank = 0;
    d.pixelometry.rows.visible = 342;
    d.pixelometry.rows.max_visible = 342;
    d.pixelometry.rows.bottom_vblank = 28;
    d.pixelometry.offset.y = 0;

    d.geometry.physical_aspect_ratio.width = 512; // sqquare
    d.geometry.physical_aspect_ratio.height = 342; // pixels

    d.pixelometry.overscan.left = d.pixelometry.overscan.right = d.pixelometry.overscan.top = d.pixelometry.overscan.bottom = 8;
}

void core::describe_io()
{
    if (jsm.described_inputs) return;
    jsm.described_inputs = true;
    initialize_chassis(pios.chassis);
    initialize_floppy_drive(pios.floppy);
    initialize_display(pios.display);
    initialize_audio(pios.audio);
    if (kind == powerbook100) {
        initialize_keyboard(pios.keyboard);
        initialize_trackball(pios.trackball);
    }
}

bool core::initialize_chassis(physical_io_device &pio)
{
    pio.init(HID_CHASSIS, true, true, true, true);
    HID_digital_button *b = &pio.chassis.digital_buttons.emplace_back();
    snprintf(b->name, sizeof(b->name), "Power");
    b->state = 1;
    b->common_id = DBCID_ch_power;
    return true;
}

bool core::initialize_floppy_drive(physical_io_device &pio)
{
    pio.init(HID_DISC_DRIVE, true, true, true, false);
    pio.disc_drive.mechanism = DDM_floppy;
    pio.disc_drive.insert_disc = &macJ_IO_insert_disk;
    pio.disc_drive.remove_disc = &macJ_IO_remove_disc;
    disc_drive.bind(pio);
    iwm.drive[0].device = nullptr;
    iwm.drive[0].ptr.bind(pio);
    iwm.drive[1].device = nullptr;
    iwm.drive[0].connected = true;
    iwm.drive[1].connected = false;
    return true;
}

bool core::initialize_display(physical_io_device &pio)
{
    pio.init(HID_DISPLAY, true, true, false, true);
    setup_crt(pio.display);
    pio.display.allocate_output(0, 512 * 342);
    pio.display.allocate_output(1, 512 * 342);
    pio.display.output_debug_metadata[0] = nullptr;
    pio.display.output_debug_metadata[1] = nullptr;
    display.crt_ptr.bind(pio);
    display.cur_output = static_cast<u8 *>(pio.display.output[0]);
    pio.display.active_draw_buffer = 0;
    display.crt = &pio.display;
    return true;
}

bool core::initialize_trackball(physical_io_device &pio)
{
    pio.init(HID_MOUSE, true, true, true, false);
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
    out.master_frame = clock.master_frame;
    out.x = clock.crt.hpos;
    out.scanline = clock.crt.vpos;
    out.master_cycle = clock.master_cycles;
}

void core::load_BIOS(multi_file_set &mfs)
{
    BUF* b = &mfs.files[0].buf;
    u16 *src_ptr = static_cast<u16 *>(b->ptr);
    u16 *dst_ptr = &ROM[0];
    // The Plus has a 128K ROM. The ROM's own checksum pass: sum of every word ^ the stored value;
    // failed -> Sad Mac class 01.
    u32 words = ROM_size >> 1;
    if (b->size >> 1 < words) words = static_cast<u32>(b->size >> 1);
    for (u32 i = 0; i < words; i++) {
        *dst_ptr = bswap_16(*src_ptr);
        src_ptr++;
        dst_ptr++;
    }
}

void core::power_on()
{
    reset();
}

void core::reset()
{
    cpu.reset();
    display.reset();
    via.reset();
    iwm.reset();
    io.irq.iswitch = io.irq.scc = io.irq.via = false;
    io.eclock = 0;
    io.ROM_overlay = true;
    // TODO: more
}

u32 core::finish_frame()
{
    u32 current_frame = clock.master_frame;
    u32 scanlines = 0;
    while (current_frame == clock.master_frame) {
        scanlines++;
        finish_scanline();

        if (::dbg.do_break) break;
    }

    return display.crt->active_draw_buffer;
}

void macJ_killall()
{
}
u32 core::finish_scanline()
{
    if (cpu.mode == M68x::exec_mode::speed_68000) {
        // 2 dots/clock
        i64 budget = (704 - clock.crt.hpos) >> 1;
        if (::dbg.do_debug) run_speed_block<true>(budget);
        else run_speed_block<false>(budget);
        return 0;
    }

    u32 current_y = clock.crt.vpos;

    while (current_y == clock.crt.vpos) {
        // TODO: add here...
        step_bus();
        if (::dbg.do_break) break;
    }
    return 0;
}

u32 core::step_master(u32 howmany)
{
    howmany >>= 1;
    if (cpu.mode == M68x::exec_mode::speed_68000) {
        if (::dbg.do_debug) run_speed_block<true>(howmany);
        else run_speed_block<false>(howmany);
        return 0;
    }
    for (u32 i = 0; i < howmany; i++) {
        step_bus();
        if (::dbg.do_break) break;
    }
    return 0;
}

void core::option_changed(const char *key, i32 value)
{
    if (strcmp(key, "m68k_speed") == 0) set_m68k_speed_mode(value != 0);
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
}
