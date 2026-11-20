#include <cstdio>
#include "c64_bus.h"
#include "c64_joypad.h"

namespace C64 {

JOYSTICK::JOYSTICK(device_instance_id instance_id) {
    pio.init(HID_CONTROLLER, false, false, true, true);
    snprintf(pio.controller.name, sizeof(pio.controller.name), "Commodore Joystick");
    pio.id = static_cast<u32>(instance_id);

    JSM_CONTROLLER *controller = &pio.controller;
    pio_new_button(controller, "up", DBCID_co_up);
    pio_new_button(controller, "down", DBCID_co_down);
    pio_new_button(controller, "left", DBCID_co_left);
    pio_new_button(controller, "right", DBCID_co_right);
    pio_new_button(controller, "fire", DBCID_co_fire1);
}

bool JOYSTICK::attach() {
    return pio_bind_buttons(pio.controller, buttons, {"up", "down", "left", "right", "fire"});
}

void JOYSTICK::detach() {
    buttons.clear();
}

u8 JOYSTICK::pin_state() {
    if (!pio.connected) return 0xFF;
    u8 pressed = 0;
    if (buttons.size() >= 5) {
        if (buttons[0]->state) pressed |= 0x01;
        if (buttons[1]->state) pressed |= 0x02;
        if (buttons[2]->state) pressed |= 0x04;
        if (buttons[3]->state) pressed |= 0x08;
        if (buttons[4]->state) pressed |= 0x10;
    }

    return static_cast<u8>(~pressed);
}

u8 JOYPORT::pin_state() const {
    return attached ? attached->pin_state() : 0xFF;
}

namespace
{

bool attach_joystick(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<JOYPORT *>(port_object);
    auto *joystick = static_cast<JOYSTICK *>(endpoint.object);
    if (!port || !joystick || (port->attached && port->attached != joystick)) return false;
    if (!joystick->attach()) return false;
    port->attached = joystick;
    joystick->pio.connected = true;
    joystick->pio.enabled = true;
    return true;
}

void detach_joystick(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<JOYPORT *>(port_object);
    auto *joystick = static_cast<JOYSTICK *>(endpoint.object);
    if (!port || port->attached != joystick) return;
    port->attached = nullptr;
    joystick->detach();
    joystick->pio.connected = false;
    joystick->pio.enabled = false;
}

}

attachment_port_binding bind_joystick_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_joystick,
        .detach = detach_joystick,
    };
    auto *computer = static_cast<core *>(device);
    JOYPORT *port = nullptr;
    if (port_id == catalog_id{"joystick.1"}) port = &computer->joy1;
    if (port_id == catalog_id{"joystick.2"}) port = &computer->joy2;
    return {
        .object = port,
        .operations = port ? &operations : nullptr,
    };
}

namespace joystick_device
{

void *create(void *context, device_instance_id instance_id) {
    return new JOYSTICK(instance_id);
}

void release(void *context, void *device) {
    delete static_cast<JOYSTICK *>(device);
}

void power_on(void *device) {
    auto &joystick = *static_cast<JOYSTICK *>(device);
    joystick.pio.enabled = joystick.pio.connected;
}

void power_off(void *device) {
    auto &joystick = *static_cast<JOYSTICK *>(device);
    joystick.pio.enabled = false;
}

attachment_endpoint_binding bind_endpoint(void *device) {
    return {
        .object = device,
    };
}

void *bind_hid(void *device) {
    return &static_cast<JOYSTICK *>(device)->pio;
}

}

} // namespace C64
