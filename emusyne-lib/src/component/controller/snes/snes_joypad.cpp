//
// Created by . on 5/9/25.
//

#include <cstring>
#include "snes_joypad.h"
#include "helpers/physical_io.h"
#include "helpers/serialize/serialize.h"

SNES_joypad::SNES_joypad(device_instance_id instance_id) {
    pio.init(HID_CONTROLLER, false, false, true, true);
    snprintf(pio.controller.name, sizeof(pio.controller.name), "Super Nintendo Controller");
    pio.id = static_cast<u32>(instance_id);

    JSM_CONTROLLER *controller = &pio.controller;
    pio_new_button(controller, "up", DBCID_co_up);
    pio_new_button(controller, "down", DBCID_co_down);
    pio_new_button(controller, "left", DBCID_co_left);
    pio_new_button(controller, "right", DBCID_co_right);
    pio_new_button(controller, "a", DBCID_co_fire2);
    pio_new_button(controller, "b", DBCID_co_fire1);
    pio_new_button(controller, "x", DBCID_co_fire3);
    pio_new_button(controller, "y", DBCID_co_fire4);
    pio_new_button(controller, "l", DBCID_co_shoulder_left);
    pio_new_button(controller, "r", DBCID_co_shoulder_right);
    pio_new_button(controller, "start", DBCID_co_start);
    pio_new_button(controller, "select", DBCID_co_select);
}

bool SNES_joypad::attach() {
    return pio_bind_buttons(pio.controller, buttons,
        {"up", "down", "left", "right", "a", "b", "x", "y", "l", "r", "start", "select"});
}

void SNES_joypad::detach() {
    buttons.clear();
}

void SNES_joypad::latch(u32 val)
{
    if (latched == val) return;
    latched = val;
    counter = 0;
    u32 bn = 0;
#define B_GET(button) input_buffer.button = buttons.at(bn++)->state
    if (latched == 0) {
        B_GET(up);
        B_GET(down);
        B_GET(left);
        B_GET(right);
        B_GET(a);
        B_GET(b);
        B_GET(x);
        B_GET(y);
        B_GET(l);
        B_GET(r);
        B_GET(start);
        B_GET(select);
    }
#undef B_GET
}

u32 SNES_joypad::data()
{
    if (latched == 1) return input_buffer.b;
    switch (counter++) {
        case 0: return input_buffer.b;
        case 1: return input_buffer.y;
        case 2: return input_buffer.select;
        case 3: return input_buffer.start;
        case 4: return input_buffer.up;
        case 5: return input_buffer.down;
        case 6: return input_buffer.left;
        case 7: return input_buffer.right;
        case 8: return input_buffer.a;
        case 9: return input_buffer.x;
        case 10: return input_buffer.l;
        case 11: return input_buffer.r;
        case 12:
        case 13:
        case 14:
        case 15:
            return 0;
    }
    counter = 16;
    return 1;
}

namespace snes_controller_device
{

void *create(void *context, device_instance_id instance_id) {
    return new SNES_joypad(instance_id);
}

void release(void *context, void *device) {
    delete static_cast<SNES_joypad *>(device);
}

void power_on(void *device) {
    auto &controller = *static_cast<SNES_joypad *>(device);
    controller.pio.enabled = controller.pio.connected;
}

void power_off(void *device) {
    auto &controller = *static_cast<SNES_joypad *>(device);
    controller.counter = 0;
    controller.latched = 0;
    controller.input_buffer = {};
    controller.pio.enabled = false;
}

void serialize(void *device, serialized_state &state) {
    auto &controller = *static_cast<SNES_joypad *>(device);
    Sadd(state, &controller.counter, sizeof(controller.counter));
    Sadd(state, &controller.latched, sizeof(controller.latched));
    Sadd(state, &controller.input_buffer, sizeof(controller.input_buffer));
}

bool deserialize(void *device, serialized_state &state, u32 version) {
    if (version != 1) return false;
    auto &controller = *static_cast<SNES_joypad *>(device);
    Sload(state, &controller.counter, sizeof(controller.counter));
    Sload(state, &controller.latched, sizeof(controller.latched));
    Sload(state, &controller.input_buffer, sizeof(controller.input_buffer));
    return true;
}

attachment_endpoint_binding bind_endpoint(void *device) {
    return {
        .object = device,
    };
}

void *bind_hid(void *device) {
    return &static_cast<SNES_joypad *>(device)->pio;
}

}
