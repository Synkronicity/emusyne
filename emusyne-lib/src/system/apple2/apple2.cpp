#include <cstdio>
#include <cassert>
#include <cstring>
#include <cstdlib>

#include "helpers/int.h"
#include "helpers/sys_interface.h"
#include "helpers/physical_io.h"
#include "helpers/hardware_session.h"

#include "component/cpu/m6502/m6502.h"
#include "component/cpu/m6502/m6502_opcodes.h"

#include "apple2.h"
#include "apple2_bus.h"
#include "apple2_catalog.h"
#include "iou.h"

/*
$D000 - $DFFF (53248 - 57343): Bank-Switched RAM (2 Banks RAM, 1 Bank ROM)
$E000 - $FFFF (57344 - 65535): Bank-Switched RAM (1 Bank RAM, 1 Bank ROM)
 */

jsm_system *apple2_new(const system_config& cfg)
{
    return new apple2::core(cfg);
}

void apple2_delete(jsm_system *sys)
{
}

namespace apple2 {


#define MAX_WIDTH 560
#define MAX_HEIGHT 192

void core::setup_crt(JSM_DISPLAY &d)
{
    d.kind = jsm::display_kinds::CRT;
    d.enabled = true;

    d.fps=59.92;
    // removed: d.fps_override_hint = 60;

    d.pixelometry.cols.left_hblank = 0;
    d.pixelometry.cols.visible = MAX_WIDTH;
    d.pixelometry.cols.max_visible = MAX_WIDTH;
    d.pixelometry.cols.right_hblank = 96;
    d.pixelometry.offset.x = 0;

    d.pixelometry.rows.top_vblank = 0;
    d.pixelometry.rows.visible = MAX_HEIGHT;
    d.pixelometry.rows.max_visible = MAX_HEIGHT;
    d.pixelometry.rows.bottom_vblank = 70;
    d.pixelometry.offset.y = 0;

    d.geometry.physical_aspect_ratio.width = 4;
    d.geometry.physical_aspect_ratio.height = 3;

    d.pixelometry.overscan.left = d.pixelometry.overscan.right = d.pixelometry.overscan.top = d.pixelometry.overscan.bottom = 0;
}

static void apple2_IO_remove_disc(jsm_system *ptr)
{

}

static void apple2_IO_insert_disk(jsm_system *jsm, physical_io_device& pio, multi_file_set& mfs)
{
    auto *th = static_cast<core *>(jsm);
    for (auto& sp : th->slots) {
        auto *d2 = dynamic_cast<slot::disk2 *>(sp.get());
        if (!d2) continue;
        for (u32 di = 0; di < 2; di++) {
            if (!d2->iwm.drive[di].connected) continue;
            if (&d2->iwm.drive[di].pio != &pio) continue;
            floppy::apple2::DISC &aflpy = d2->iwm.my_disks.emplace_back();
            if (!aflpy.load(mfs.files[0].name, mfs.files[0].buf)) {
                printf("\nFailed to load disk: %s", mfs.files[0].name);
                d2->iwm.my_disks.pop_back();
                return;
            }
            d2->iwm.drive[di].disc = &aflpy;
            return;
        }
    }
}

void core::setup_audio(float fps) {
    physical_io_device &pio = pios.audio;
    pio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    JSM_AUDIO_CHANNEL *chan = &pio.audio_channel;
    chan->sample_rate = 1'020'484;
    chan->low_pass_filter = 8000;
}

void core::set_audio_ring(audio_output_ring *ring)
{
    iou.audio_ring = ring;
}

void core::describe_io()
{
    if (described_inputs) return;
    described_inputs = true;

    iou.setup_keyboard(pios.keyboard);
    iou.keyboard_pio = &pios.keyboard;

    physical_io_device *chassis = &pios.chassis;
    chassis->init(HID_CHASSIS, true, true, true, true);
    HID_digital_button* b;
    b = &chassis->chassis.digital_buttons.emplace_back();
    snprintf(b->name, sizeof(b->name), "Power");
    b->state = 1;
    b->common_id = DBCID_ch_power;

    for (auto& sp : slots) {
        auto *d2 = dynamic_cast<slot::disk2 *>(sp.get());
        if (!d2) continue;
        for (u32 di = 0; di < 2; di++) {
            physical_io_device *d = &d2->iwm.drive[di].pio;
            d->init(HID_DISC_DRIVE, true, true, true, false);
            d->disc_drive.mechanism = DDM_floppy;
            d->disc_drive.insert_disc = &apple2_IO_insert_disk;
            d->disc_drive.remove_disc = &apple2_IO_remove_disc;
            d2->iwm.drive[di].device = nullptr;
            d2->iwm.drive[di].ptr.bind(*d);
            d2->iwm.drive[di].connected = true;
        }
    }

    physical_io_device *d = &pios.display;
    d->init(HID_DISPLAY, true, true, false, true);
    iou.display_pio = d;
    d->display.allocate_output(0, MAX_WIDTH*MAX_HEIGHT);
    d->display.allocate_output(1, MAX_WIDTH*MAX_HEIGHT);
    d->display.output_debug_metadata[0] = nullptr;
    d->display.output_debug_metadata[1] = nullptr;
    iou.cur_output = static_cast<u8 *>(d->display.output[0]);
    d->display.active_draw_buffer = 0;
    setup_crt(d->display);

    setup_audio(59.92);

    iou.display = &d->display;
}

bool core::populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) {
    hardware_catalog &catalog = get_hardware_catalog();
    const device_type_description *joystick_type = catalog.find_device_type({"apple2e.joystick"});
    const device_type_description *disk2_type = catalog.find_device_type({"apple2e.disk2_controller"});
    const device_type_description *drive_type = catalog.find_device_type({"apple2e.disk_drive"});
    if (!joystick_type || !disk2_type || !drive_type) {
        error.kind = SEK_unknown_device_type;
        if (!joystick_type) error.item_id = "apple2e.joystick";
        else if (!disk2_type)
            error.item_id = "apple2e.disk2_controller";
        else
            error.item_id = "apple2e.disk_drive";
        error.message = "Apple IIe device type is not registered";
        return false;
    }

    device_instance *joystick = session.create_independent_device(*joystick_type, 0, error);
    if (!joystick || !session.attach(root_device_id, {"game_io"}, joystick->id, {"game_io"}, DR_attached, error))
        return false;

    bool primary_disk_controller = true;
    for (u32 slot = 1; slot < NUM_SLOTS; ++slot) {
        auto *card = dynamic_cast<slot::disk2 *>(slots[slot].get());
        if (!card) continue;
        device_instance *card_device = session.add_owned_device(root_device_id, *disk2_type, DO_installed, card,
            nullptr, error);
        const std::string port_id = "slot." + std::to_string(slot);
        if (!card_device || !session.attach(root_device_id, {port_id}, card_device->id, {"slot"}, DR_attached, error))
            return false;

        for (u32 drive = 0; drive < 2; ++drive) {
            device_instance *drive_device = session.add_owned_device(card_device->id, *drive_type, DO_integrated,
                &card->iwm.drive[drive], nullptr, error,
                primary_disk_controller ? catalog_id{drive == 0 ? "apple2e.floppy.1" : "apple2e.floppy.2"}
                                        : catalog_id{});
            if (!drive_device ||
                !session.attach(card_device->id, {drive == 0 ? "drive.1" : "drive.2"}, drive_device->id, {"controller"},
                    DR_attached, error))
                return false;
        }
        primary_disk_controller = false;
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

void core::get_framevars(framevars &out)
{
    out.master_frame = clock.frames_since_restart;
    out.x = clock.crt_x;
    out.scanline = clock.crt_y;
}

void core::killall()
{

}

u32 core::finish_frame()
{
    if (::dbg.do_debug) run_frame<true>();
    else run_frame<false>();
    return iou.display->active_draw_buffer;
}

template<bool do_debug>
void core::run_frame()
{
    u32 current_frame = clock.frames_since_restart;
    while (current_frame == clock.frames_since_restart) {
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
    u32 current_y = clock.crt_y;

    while (current_y == clock.crt_y) {
        cycle<do_debug>();
        if constexpr (do_debug) {
            if (::dbg.do_break) break;
        }
    }
}

u32 core::step_master(u32 howmany)
{
    i32 todo = (howmany >> 1);
    if (todo == 0) todo = 1;
    for (i32 i = 0; i < todo; i++) {
        if (::dbg.do_debug) cycle<true>();
        else cycle<false>();
        if (::dbg.do_break) break;
    }
    return 0;
}

void core::load_BIOS(multi_file_set &mfs)
{
    auto *b = &mfs.files[0].buf;
    mmu.ROM.allocate(b->size);
    memcpy(mmu.ROM.ptr, b->ptr, b->size);

    b = &mfs.files[1].buf;
    iou.ROM.allocate(b->size);
    memcpy(iou.ROM.ptr, b->ptr, b->size);
    iou.detect_video_ROM();

    if (mfs.files.size() > 2 && mfs.files[2].buf.size > 0) {
        b = &mfs.files[2].buf;
        for (auto& sp : slots) {
            auto *d2 = dynamic_cast<slot::disk2 *>(sp.get());
            if (!d2) continue;
            d2->rom.allocate(b->size);
            memcpy(d2->rom.ptr, b->ptr, b->size);
            break;
        }
    }
}

}
