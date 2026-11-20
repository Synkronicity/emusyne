#include "system/apple2/apple2_input_devices.h"

namespace apple2
{

joystick_device::joystick_device(device_instance_id instance_id) {
    pio.init(HID_CONTROLLER, false, false, true, true);
    pio.id = static_cast<u32>(instance_id);
    snprintf(pio.controller.name, sizeof(pio.controller.name), "Apple IIe Joystick");

    JSM_CONTROLLER &controller = pio.controller;
    pio_new_button(&controller, "up", DBCID_co_up);
    pio_new_button(&controller, "down", DBCID_co_down);
    pio_new_button(&controller, "left", DBCID_co_left);
    pio_new_button(&controller, "right", DBCID_co_right);
    pio_new_button(&controller, "fire1", DBCID_co_fire1);
    pio_new_button(&controller, "fire2", DBCID_co_fire2);
}

namespace joystick_factory
{

void *create(void *context, device_instance_id instance_id) {
    return new joystick_device(instance_id);
}

void release(void *context, void *device) {
    delete static_cast<joystick_device *>(device);
}

void power_on(void *device) {
    auto &joystick = *static_cast<joystick_device *>(device);
    joystick.pio.enabled = joystick.pio.connected;
}

void power_off(void *device) {
    auto &joystick = *static_cast<joystick_device *>(device);
    joystick.pio.enabled = false;
}

attachment_endpoint_binding bind_endpoint(void *device) {
    return {
        .object = device,
    };
}

void *bind_hid(void *device) {
    return &static_cast<joystick_device *>(device)->pio;
}

}

}
