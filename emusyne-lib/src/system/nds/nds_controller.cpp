#include "nds_bus.h"
#include "nds_controller.h"

namespace NDS {

u32 CONTROLLER::get_state(u32 byte)
{
    JSM_TOUCHSCREEN *tsc = &bus->spi.touchscr.pio->touchscreen;
    u32 v = 0;
#define B_GET(bit, num) v |= buttons.at(num)->state << bit
    B_GET(0, 4); // A
    B_GET(1, 5); // B
    B_GET(2, 9); // select
    B_GET(3, 8); // start
    B_GET(4, 3); // right
    B_GET(5, 2); // left
    B_GET(6, 0); // up
    B_GET(7, 1); // down
    B_GET(8, 7); // R button
    B_GET(9, 6); // L button
    B_GET(16, 10); // X button
    B_GET(17, 11); // Y button
#undef B_GET
    // pen down bit 22
    v |= (tsc->touch.down << 22);
    v ^= 0x007FFFFF;
    v &= 0x007F03FF;

    if (byte == 0) return v & 0xFF;
    if (byte == 1) return (v >> 8) & 0xFF;
    if (byte == 2) {
        return (v >> 16) & 0x7F;
    }
    printf("\nWHAT!?!?!?!?");
    return v;
}


void CONTROLLER::setup_pio(physical_io_device *d)
{
    d->init(HID_CONTROLLER, true, true, true, false);

    snprintf(d->controller.name, sizeof(d->controller.name), "%s", "NDS Input");
    d->id = 0;
    d->kind = HID_CONTROLLER;
    d->connected = true;
    d->enabled = true;

    JSM_CONTROLLER* cnt = &d->controller;

    cnt->digital_buttons.reserve(12);
    // up down left right a b start select. in that order
    pio_new_button(cnt, "up", DBCID_co_up);
    pio_new_button(cnt, "down", DBCID_co_down);
    pio_new_button(cnt, "left", DBCID_co_left);
    pio_new_button(cnt, "right", DBCID_co_right);
    pio_new_button(cnt, "a", DBCID_co_fire2);
    pio_new_button(cnt, "b", DBCID_co_fire1);
    pio_new_button(cnt, "l", DBCID_co_shoulder_left);
    pio_new_button(cnt, "r", DBCID_co_shoulder_right);
    pio_new_button(cnt, "start", DBCID_co_start);
    pio_new_button(cnt, "select", DBCID_co_select);
    // NDS face layout: X=north, Y=west, A=east, B=south
    pio_new_button(cnt, "x", DBCID_co_fire3);
    pio_new_button(cnt, "y", DBCID_co_fire4);
    if (!pio_bind_buttons(*cnt, buttons,
        {"up", "down", "left", "right", "a", "b", "l", "r", "start", "select", "x", "y"}))
        NOGOHERE;

    // The DS itself has no analog stick.
    auto add_axis = [&](const char *nm, u32 id) {
        auto &a = cnt->analog_axes.emplace_back();
        snprintf(a.name, sizeof(a.name), "%s", nm);
        a.id = id;
        a.enabled = false;
        a.min = 0;
        a.max = 65535;
        a.neutral = 0x8000;
        a.physical_value = a.neutral;
        a.value = a.neutral;
    };
    add_axis("stick_x", 0);
    add_axis("stick_y", 1);

    pio = d;
}
}
