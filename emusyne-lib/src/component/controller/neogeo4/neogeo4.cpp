//
// Created by . on 5/12/26.
//

#include "neogeo4.h"

namespace NEOGEO {

u8 controller_4button::read_buttons() const {
#define B_GET(num) out |= buttons.at(num)->state << num
    u8 out = 0;
    for (u32 i = 0; i < 8; i++) {
        B_GET(i);
    }

    return out ^ 0xFF;
}
#undef B_GET

#define B_GET(num) out |= buttons.at(num)->state << (num - 8)
u8 controller_4button::read_controls() const {
    u8 out = 0;
    B_GET(8);
    B_GET(9);
    return out ^ 3;
}
#undef B_GET

void controller_4button::write_outputs(u8 val) {

}

controller_4button::controller_4button(device_instance_id instance_id) {
    pio.init(HID_CONTROLLER, false, false, true, true);
    snprintf(pio.controller.name, sizeof(pio.controller.name), "Neo Geo Controller");
    pio.id = static_cast<u32>(instance_id);

    JSM_CONTROLLER *cnt = &pio.controller;

    pio_new_button(cnt, "up", DBCID_co_up);
    pio_new_button(cnt, "down", DBCID_co_down);
    pio_new_button(cnt, "left", DBCID_co_left);
    pio_new_button(cnt, "right", DBCID_co_right);
    pio_new_button(cnt, "a", DBCID_co_fire1);
    pio_new_button(cnt, "b", DBCID_co_fire2);
    pio_new_button(cnt, "c", DBCID_co_fire3);
    pio_new_button(cnt, "d", DBCID_co_fire4);
    pio_new_button(cnt, "start", DBCID_co_start);
    pio_new_button(cnt, "select", DBCID_co_select);
}

bool controller_4button::attach() {
    return pio_bind_buttons(pio.controller, buttons,
        {"up", "down", "left", "right", "a", "b", "c", "d", "start", "select"});
}

void controller_4button::detach() {
    buttons.clear();
}

namespace controller_device
{

void *create(void *context, device_instance_id instance_id) {
    return new controller_4button(instance_id);
}

void release(void *context, void *device) {
    delete static_cast<controller_4button *>(device);
}

void power_on(void *device) {
    auto &controller = *static_cast<controller_4button *>(device);
    controller.pio.enabled = controller.pio.connected;
}

void power_off(void *device) {
    auto &controller = *static_cast<controller_4button *>(device);
    controller.pio.enabled = false;
}

attachment_endpoint_binding bind_endpoint(void *device) {
    return {
        .object = device,
    };
}

void *bind_hid(void *device) {
    return &static_cast<controller_4button *>(device)->pio;
}

}

}
