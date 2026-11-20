#include "nes_joypad.h"
#include "helpers/serialize/serialize.h"

NES_joypad::NES_joypad(device_instance_id instance_id)
{
    pio.init(HID_CONTROLLER, false, false, true, true);
    snprintf(pio.controller.name, sizeof(pio.controller.name), "NES Controller");
    pio.id = static_cast<u32>(instance_id);

    JSM_CONTROLLER &controller = pio.controller;
    pio_new_button(&controller, "up", DBCID_co_up);
    pio_new_button(&controller, "down", DBCID_co_down);
    pio_new_button(&controller, "left", DBCID_co_left);
    pio_new_button(&controller, "right", DBCID_co_right);
    pio_new_button(&controller, "a", DBCID_co_fire1);
    pio_new_button(&controller, "b", DBCID_co_fire2);
    pio_new_button(&controller, "start", DBCID_co_start);
    pio_new_button(&controller, "select", DBCID_co_select);
}

bool NES_joypad::attach() {
    return pio_bind_buttons(pio.controller, buttons,
        {"up", "down", "left", "right", "a", "b", "start", "select"});
}

void NES_joypad::detach() {
    buttons.clear();
}

void NES_joypad::latch(u32 what)
{
    if (latched == what) return;
    latched = what;
    counter = 0;
    if (latched == 0) {
        if (pio.connected) {
#define B_GET(button, num) input_buffer.button = buttons.at(num)->state
            B_GET(up, 0);
            B_GET(down, 1);
            B_GET(left, 2);
            B_GET(right, 3);
            B_GET(a, 4);
            B_GET(b, 5);
            B_GET(start, 6);
            B_GET(select, 7);
#undef B_GET
        }
    }
}

u32 NES_joypad::data()
{
    if (latched == 1) {
        return input_buffer.a;
    }

    switch (counter++) {
        case 0: return input_buffer.a;
        case 1: return input_buffer.b;
        case 2: return input_buffer.select;
        case 3: return input_buffer.start;
        case 4: return input_buffer.up;
        case 5: return input_buffer.down;
        case 6: return input_buffer.left;
        case 7: return input_buffer.right;
    }

    counter = 8;
    return 1;
}

namespace nes_controller_device
{

void *create(void *context, device_instance_id instance_id) {
    return new NES_joypad(instance_id);
}

void release(void *context, void *device) {
    delete static_cast<NES_joypad *>(device);
}

void power_on(void *device) {
    auto &controller = *static_cast<NES_joypad *>(device);
    controller.pio.enabled = controller.pio.connected;
}

void power_off(void *device) {
    auto &controller = *static_cast<NES_joypad *>(device);
    controller.counter = 0;
    controller.latched = 0;
    controller.input_buffer = {};
    controller.pio.enabled = false;
}

void serialize(void *device, serialized_state &state) {
    auto &controller = *static_cast<NES_joypad *>(device);
    Sadd(state, &controller.counter, sizeof(controller.counter));
    Sadd(state, &controller.latched, sizeof(controller.latched));
    Sadd(state, &controller.input_buffer, sizeof(controller.input_buffer));
}

bool deserialize(void *device, serialized_state &state, u32 version) {
    if (version != 1) return false;
    auto &controller = *static_cast<NES_joypad *>(device);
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
    return &static_cast<NES_joypad *>(device)->pio;
}

}
