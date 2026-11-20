//
// Created by . on 5/17/26.
//

#include "atari2600_controller.h"
#include "helpers/serialize/serialize.h"

namespace atari2600 {


void CONTROLLER::setup(u32 num, const char *name)
{
    pio.init(HID_CONTROLLER, false, false, true, true);
    connected = false;

    snprintf(pio.controller.name, sizeof(pio.controller.name), "%s", name);
    pio.id = num;
    pio.kind = HID_CONTROLLER;
    pio.connected = false;
    pio.enabled = false;

    auto *cnt = &pio.controller;

    // up down left right a b start select. in that order
    pio_new_button(cnt, "up", DBCID_co_up);
    pio_new_button(cnt, "down", DBCID_co_down);
    pio_new_button(cnt, "left", DBCID_co_left);
    pio_new_button(cnt, "right", DBCID_co_right);
    pio_new_button(cnt, "fire", DBCID_co_fire1);
}

u8 CONTROLLER::read_INPT() {
    if (!connected) return 1;
    return inputs.fire ^ 1;
}

u8 CONTROLLER::read_SWCHA() {
    if (!connected) return 0x0F;
    return ((inputs.up ^ 1) << 0) |
        ((inputs.down ^ 1) << 1) |
        ((inputs.left ^ 1) << 2) |
        ((inputs.right ^ 1) << 3);
}

void CONTROLLER::latch() {
    if (!connected) return;

#define B_GET(button, num) inputs.button = buttons.at(num)->state
    B_GET(up, 0);
    B_GET(down, 1);
    B_GET(left, 2);
    B_GET(right, 3);
    B_GET(fire, 4);
#undef B_GET

}

bool CONTROLLER::attach() {
    return pio_bind_buttons(pio.controller, buttons, {"up", "down", "left", "right", "fire"});
}

void CONTROLLER::detach() {
    buttons.clear();
}

namespace controller_device
{

void *create(void *context, device_instance_id instance_id) {
    auto *controller = new CONTROLLER;
    controller->setup(static_cast<u32>(instance_id), "Atari CX10 Joystick");
    return controller;
}

void release(void *context, void *device) {
    delete static_cast<CONTROLLER *>(device);
}

void power_on(void *device) {
    auto *controller = static_cast<CONTROLLER *>(device);
    controller->pio.enabled = controller->pio.connected;
}

void power_off(void *device) {
    auto *controller = static_cast<CONTROLLER *>(device);
    controller->pio.enabled = false;
    controller->inputs = {};
}

void serialize(void *device, serialized_state &state) {
    auto &controller = *static_cast<CONTROLLER *>(device);
    Sadd(state, &controller.inputs, sizeof(controller.inputs));
}

bool deserialize(void *device, serialized_state &state, u32 version) {
    if (version != 1) return false;
    auto &controller = *static_cast<CONTROLLER *>(device);
    Sload(state, &controller.inputs, sizeof(controller.inputs));
    return true;
}

attachment_endpoint_binding bind_endpoint(void *device) {
    return {
        .object = device,
    };
}

void *bind_hid(void *device) {
    return &static_cast<CONTROLLER *>(device)->pio;
}

}

}
