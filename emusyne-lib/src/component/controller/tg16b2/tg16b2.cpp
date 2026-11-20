//
// Created by . on 7/13/25.
//

#include "tg16b2.h"
#include "helpers/serialize/serialize.h"

static bool attach_controller(void *device) {
    return static_cast<TG16::controller_2button *>(device)->attach();
}

static void detach_controller(void *device) {
    static_cast<TG16::controller_2button *>(device)->detach();
}

static u8 read_controller(void *device) {
    return static_cast<TG16::controller_2button *>(device)->read_data();
}

static void write_controller(void *device, u8 value) {
    static_cast<TG16::controller_2button *>(device)->write_data(value);
}

static physical_io_device *controller_physical_io(void *device) {
    return &static_cast<TG16::controller_2button *>(device)->pio;
}

const tg16_controller_operations tg16_2button_operations{
    .attach = attach_controller,
    .detach = detach_controller,
    .read = read_controller,
    .write = write_controller,
    .physical_io = controller_physical_io,
};

namespace TG16 {

controller_2button::controller_2button(device_instance_id instance_id) {
    pio.init(HID_CONTROLLER, false, false, true, true);
    snprintf(pio.controller.name, sizeof(pio.controller.name), "PC Engine 2-Button Controller");
    pio.id = static_cast<u32>(instance_id);

    JSM_CONTROLLER *cnt = &pio.controller;

    // up down left right a b start select. in that order
    pio_new_button(cnt, "up", DBCID_co_up);
    pio_new_button(cnt, "right", DBCID_co_right);
    pio_new_button(cnt, "down", DBCID_co_down);
    pio_new_button(cnt, "left", DBCID_co_left);
    pio_new_button(cnt, "i", DBCID_co_fire1);
    pio_new_button(cnt, "ii", DBCID_co_fire2);
    pio_new_button(cnt, "select", DBCID_co_select);
    pio_new_button(cnt, "run", DBCID_co_start);
}

bool controller_2button::attach() {
    return pio_bind_buttons(pio.controller, buttons,
        {"up", "right", "down", "left", "i", "ii", "select", "run"});
}

void controller_2button::detach() {
    buttons.clear();
}

u8 controller_2button::read_data()
{
    if (clr) return 0;

    u32 data = 0;
#define B_GET(num, snum) data |= buttons.at(num)->state << snum
    if (sel) {
        B_GET(0, 0); // up
        B_GET(1, 1); // right
        B_GET(2, 2); // down
        B_GET(3, 3); // left
    }
    else {
        B_GET(4, 0); // I
        B_GET(5, 1); // II
        B_GET(6, 2); // select
        B_GET(7, 3); // run
    }
#undef B_GET
    data ^= 0x0F;
    return data;
}

void controller_2button::write_data(u8 val)
{
    sel = val & 1;
    clr = (val >> 1) & 1;
}

namespace controller_device
{

void *create(void *context, device_instance_id instance_id) {
    return new controller_2button(instance_id);
}

void release(void *context, void *device) {
    delete static_cast<controller_2button *>(device);
}

void power_on(void *device) {
    auto &controller = *static_cast<controller_2button *>(device);
    controller.pio.enabled = controller.pio.connected;
}

void power_off(void *device) {
    auto &controller = *static_cast<controller_2button *>(device);
    controller.sel = 0;
    controller.clr = 0;
    controller.pio.enabled = false;
}

void serialize(void *device, serialized_state &state) {
    auto &controller = *static_cast<controller_2button *>(device);
    Sadd(state, &controller.sel, sizeof(controller.sel));
    Sadd(state, &controller.clr, sizeof(controller.clr));
}

bool deserialize(void *device, serialized_state &state, u32 version) {
    if (version != 1) return false;
    auto &controller = *static_cast<controller_2button *>(device);
    Sload(state, &controller.sel, sizeof(controller.sel));
    Sload(state, &controller.clr, sizeof(controller.clr));
    return true;
}

attachment_endpoint_binding bind_endpoint(void *device) {
    return {
        .object = device,
        .operations = &tg16_2button_operations,
    };
}

void *bind_hid(void *device) {
    return &static_cast<controller_2button *>(device)->pio;
}

}

}
