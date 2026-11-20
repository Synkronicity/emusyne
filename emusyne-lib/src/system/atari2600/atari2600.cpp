#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <cstring>

#include "atari2600_bus.h"
#include "atari2600.h"
#include "cart.h"
#include "helpers/hardware_session.h"

jsm_system *atari2600_new(bool pal) {
    auto *th = new atari2600::core();
    th->pal = pal;
    th->tia.pal = pal;
    return th;
}

void atari2600_delete(jsm_system *sys)
{
}

namespace atari2600 {

static void setup_crt(JSM_DISPLAY *d, bool pal)
{
    d->kind = jsm::CRT;
    d->enabled = true;

    // NTSC 3.579545 MHz / (228 x 262) ~59.923 Hz; PAL 3.546894 MHz / (228 x 312) ~49.86 Hz
    d->fps = pal ? (3546894.0 / (228.0 * 312.0)) : (3579545.0 / (228.0 * 262.0));

    d->pixelometry.cols.left_hblank = 1;
    d->pixelometry.cols.right_hblank = 85;
    d->pixelometry.cols.visible = 160;
    d->pixelometry.cols.max_visible = 160;
    d->pixelometry.offset.x = 1;

    d->pixelometry.rows.top_vblank = 1;
    d->pixelometry.rows.visible = 192;
    d->pixelometry.rows.max_visible = 192;
    d->pixelometry.rows.bottom_vblank = 21;
    d->pixelometry.offset.y = 1;

    d->geometry.physical_aspect_ratio.width = 4;
    d->geometry.physical_aspect_ratio.height = 3;

    d->pixelometry.overscan.left = d->pixelometry.overscan.right = d->pixelometry.overscan.top = d->pixelometry.overscan.bottom = 8;
}

static void atari2600IO_load_cart(jsm_system *sys, multi_file_set &mfs, physical_io_device &which_pio) {

    auto *th = dynamic_cast<core *>(sys);
    th->cart.load(mfs, which_pio);
}

static void atari2600IO_unload_cart(jsm_system *sys)
{

}

void core::describe_io()
{
    if (described_inputs) return;
    described_inputs = true;

    pios.chassis.init(HID_CHASSIS, true, true, true, true);
    HID_digital_button *b = &pios.chassis.chassis.digital_buttons.emplace_back();
    snprintf(b->name, sizeof(b->name), "Power");
    b->state = 1;
    b->common_id = DBCID_ch_power;

    b = &pios.chassis.chassis.digital_buttons.emplace_back();
    b->common_id = DBCID_ch_reset;
    snprintf(b->name, sizeof(b->name), "Reset");
    b->state = 0;

    b = &pios.chassis.chassis.digital_buttons.emplace_back();
    b->common_id = DBCID_ch_diff_left;
    b->kind = DBK_SWITCH;
    snprintf(b->name, sizeof(b->name), "Left Difficulty");
    b->state = 0;

    b = &pios.chassis.chassis.digital_buttons.emplace_back();
    b->common_id = DBCID_ch_diff_right;
    b->kind = DBK_SWITCH;
    snprintf(b->name, sizeof(b->name), "Right Difficulty");
    b->state = 0;

    b = &pios.chassis.chassis.digital_buttons.emplace_back();
    b->common_id = DBCID_ch_color;
    b->kind = DBK_SWITCH;
    snprintf(b->name, sizeof(b->name), "Color / B&W");
    b->state = 1;

    b = &pios.chassis.chassis.digital_buttons.emplace_back();
    b->common_id = DBCID_ch_game_select;
    snprintf(b->name, sizeof(b->name), "Game Select");
    b->state = 0;

    pios.cartridge.init(HID_CART_PORT, true, true, true, false);
    pios.cartridge.cartridge_port.load_cart = &atari2600IO_load_cart;
    pios.cartridge.cartridge_port.unload_cart = &atari2600IO_unload_cart;

    pios.display.init(HID_DISPLAY, true, true, false, true);
    setup_crt(&pios.display.display, pal);
    pios.display.display.allocate_output(0, 160 * 228 * 2);
    pios.display.display.allocate_output(1, 160 * 228 * 2);
    memset(pios.display.display.output[0], 0, 160 * 228 * 2);
    memset(pios.display.display.output[1], 0, 160 * 228 * 2);
    pios.display.display.output_debug_metadata[0] = nullptr;
    pios.display.display.output_debug_metadata[1] = nullptr;
    pios.display.display.active_draw_buffer = 0;
    tia.display_ptr.bind(pios.display);
    tia.cur_output = static_cast<u8 *>(pios.display.display.output[0]);
    tia.display = &pios.display.display;
}

bool core::populate_hardware_session(emulation_session &session, u64 root_device_id, session_error &error) {
    hardware_catalog &catalog = get_hardware_catalog();
    const device_type_description *controller_type = catalog.find_device_type({"atari_2600.joystick"});
    if (!controller_type) {
        error.kind = SEK_unknown_device_type;
        error.item_id = "atari_2600.joystick";
        error.message = "Atari 2600 joystick type is not registered";
        return false;
    }
    controller_ports[0].attached = nullptr;
    controller_ports[1].attached = nullptr;

    device_instance *controllers[2]{
        session.create_independent_device(*controller_type, 0, error),
        nullptr,
    };
    if (!controllers[0]) return false;
    controllers[1] = session.create_independent_device(*controller_type, 0, error);
    if (!controllers[1]) return false;

    if (!session.attach(root_device_id, {"controller.1"}, controllers[0]->id, {"console"}, DR_attached, error))
        return false;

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
    
    out.master_frame = tia.master_frame;
    out.x = tia.hcounter;
    out.scanline = tia.vcounter;
}

void core::latch_inputs()
{
    CONTROLLER *port_1 = controller_ports[0].attached;
    CONTROLLER *port_2 = controller_ports[1].attached;
    if (port_1) port_1->latch();
    if (port_2) port_2->latch();

    JSM_CHASSIS &ch = pios.chassis.chassis;
    case_switches.reset = ch.button_state(DBCID_ch_reset);
    case_switches.p0_difficulty = ch.button_state(DBCID_ch_diff_left);
    case_switches.p1_difficulty = ch.button_state(DBCID_ch_diff_right);
    case_switches.color = ch.button_state(DBCID_ch_color);
    case_switches.select = ch.button_state(DBCID_ch_game_select);

    // Now refresh input stuff! YAY!
    tia.io.INPT[0] = tia.io.INPT[1] = tia.io.INPT[2] = tia.io.INPT[3] = tia.io.INPT[4] = tia.io.INPT[5] = 0;
    riot.io.SWCHA = 0;
    riot.io.SWCHB &= 0b00110100; // Preserve the bits not driven by console switches

    // Do switches
    riot.io.SWCHB |=
            (case_switches.reset ^ 1) |
            ((case_switches.select ^ 1) << 1) |
            (case_switches.color << 3) |
            (case_switches.p0_difficulty << 6) |
            (case_switches.p1_difficulty << 7);

    // P0 controller
    riot.io.SWCHA |= (port_1 ? port_1->read_SWCHA() : 0x0F) << 4;

    tia.io.INPT[4] |= ((port_1 ? port_1->read_INPT() : 1) << 7);

    //P1 controller
    riot.io.SWCHA |= port_2 ? port_2->read_SWCHA() : 0x0F;

    tia.io.INPT[5] |= ((port_2 ? port_2->read_INPT() : 1) << 7);
}

void core::killall()
{

}

u32 core::finish_frame()
{
    latch_inputs();
    if (::dbg.do_debug) run_frame<true>();
    else run_frame<false>();
    return 0; // TODO tia.last_used_buffer;
}

template<bool do_debug>
void core::run_frame()
{
    u32 current_frame = tia.master_frame;
    while (tia.master_frame == current_frame) {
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
    latch_inputs();

    u32 start_y = tia.vcounter;
    while (tia.vcounter == start_y) {
        master_cycle<do_debug>();
        if constexpr (do_debug) {
            if (::dbg.do_break) break;
        }
    }
}

template<bool do_debug>
void core::master_cycle()
{
    tia.run_cycle();
    if ((master_clock % 3) == 0) {
        CPU_run_cycle<do_debug>();
        riot.cycle();
    }
    master_clock++;
}

u32 core::step_master(u32 howmany)
{
    cycles_left += static_cast<i32>(howmany);
    if (howmany > 1) latch_inputs();
    while (cycles_left > 0) {
        if (::dbg.do_debug) master_cycle<true>();
        else master_cycle<false>();
        cycles_left--;
        if (::dbg.do_break) break;
    }
    return 0;
}

void core::load_BIOS(multi_file_set& mfs)
{
    printf("\nAtari 2600 doesn't have a BIOS...?");
}
}
