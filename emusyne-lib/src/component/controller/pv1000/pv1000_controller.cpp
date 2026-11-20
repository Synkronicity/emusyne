//
// Created by . on 3/28/26.
//

#include "pv1000_controller.h"
#include "helpers/serialize/serialize.h"

CASIO_PV1000_controller::CASIO_PV1000_controller(device_instance_id instance_id) {
    pio.init(HID_CONTROLLER, false, false, true, true);
    num = static_cast<u32>(instance_id);
    snprintf(pio.controller.name, sizeof(pio.controller.name), "PV-1000 Controller");
    pio.id = num;

    JSM_CONTROLLER *controller = &pio.controller;
    pio_new_button(controller, "up", DBCID_co_up);
    pio_new_button(controller, "down", DBCID_co_down);
    pio_new_button(controller, "left", DBCID_co_left);
    pio_new_button(controller, "right", DBCID_co_right);
    pio_new_button(controller, "1", DBCID_co_fire1);
    pio_new_button(controller, "2", DBCID_co_fire2);
    pio_new_button(controller, "start", DBCID_co_start);
    pio_new_button(controller, "select", DBCID_co_select);
}

u8 CASIO_PV1000_controller::read() {
    return io.input;
}

void CASIO_PV1000_controller::write(u8 val) {
    if (!connected) return;
    if (pio.connected) {
        io.input = 0;
#define B_GET(button_num, bit_num) io.input |= buttons.at(button_num)->state << bit_num
        if (val & 1) {
            // select, start
            B_GET(7, 0);
            B_GET(6, 1);
        }
        if (val & 2) {
            // down, right
            B_GET(1, 0);
            B_GET(3, 1);
        }
        if (val & 4) {
            // left, up
            B_GET(2, 0);
            B_GET(0, 1);
        }
        if (val & 8) {
            //1, 2
            B_GET(4, 0);
            B_GET(5, 1);
        }
    }
}

bool CASIO_PV1000_controller::attach() {
    return pio_bind_buttons(pio.controller, buttons,
        {"up", "down", "left", "right", "1", "2", "start", "select"});
}

void CASIO_PV1000_controller::detach() {
    buttons.clear();
}

namespace pv1000_controller_device
{

void *create(void *context, device_instance_id instance_id) {
    return new CASIO_PV1000_controller(instance_id);
}

void release(void *context, void *device) {
    delete static_cast<CASIO_PV1000_controller *>(device);
}

void power_on(void *device) {
    auto &controller = *static_cast<CASIO_PV1000_controller *>(device);
    controller.pio.enabled = controller.pio.connected;
}

void power_off(void *device) {
    auto &controller = *static_cast<CASIO_PV1000_controller *>(device);
    controller.io = {};
    controller.pio.enabled = false;
}

void serialize(void *device, serialized_state &state) {
    auto &controller = *static_cast<CASIO_PV1000_controller *>(device);
    Sadd(state, &controller.io.input, sizeof(controller.io.input));
}

bool deserialize(void *device, serialized_state &state, u32 version) {
    if (version != 1) return false;
    auto &controller = *static_cast<CASIO_PV1000_controller *>(device);
    Sload(state, &controller.io.input, sizeof(controller.io.input));
    return true;
}

attachment_endpoint_binding bind_endpoint(void *device) {
    return {
        .object = device,
    };
}

void *bind_hid(void *device) {
    return &static_cast<CASIO_PV1000_controller *>(device)->pio;
}

}
