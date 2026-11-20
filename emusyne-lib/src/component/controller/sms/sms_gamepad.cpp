#include "helpers/physical_io.h"
#include "sms_gamepad.h"

static bool smsgg_de9_attach(void *device, const sega_de9_host_context &host) {
    return static_cast<SMSGG_gamepad *>(device)->attach(host);
}

static void smsgg_de9_detach(void *device) {
    static_cast<SMSGG_gamepad *>(device)->detach();
}

static u8 smsgg_de9_read(void *device) {
    return static_cast<SMSGG_gamepad *>(device)->read();
}

static physical_io_device *smsgg_de9_physical_io(void *device) {
    return &static_cast<SMSGG_gamepad *>(device)->pio;
}

const sega_de9_device_operations smsgg_de9_operations{
    .attach = smsgg_de9_attach,
    .detach = smsgg_de9_detach,
    .read = smsgg_de9_read,
    .physical_io = smsgg_de9_physical_io,
};

SMSGG_gamepad::SMSGG_gamepad(device_instance_id instance_id, bool start_button) {
    pio.init(HID_CONTROLLER, false, false, true, true);
    snprintf(pio.controller.name, sizeof(pio.controller.name), "Sega Two-Button Controller");
    pio.id = static_cast<u32>(instance_id);
    has_start = start_button;

    JSM_CONTROLLER *cnt = &pio.controller;

    // up down left right a b start select. in that order
    pio_new_button(cnt, "up", DBCID_co_up);
    pio_new_button(cnt, "down", DBCID_co_down);
    pio_new_button(cnt, "left", DBCID_co_left);
    pio_new_button(cnt, "right", DBCID_co_right);
    pio_new_button(cnt, "1", DBCID_co_fire1);
    pio_new_button(cnt, "2", DBCID_co_fire2);
    if (start_button) pio_new_button(cnt, "start", DBCID_co_start);
}

bool SMSGG_gamepad::attach(const sega_de9_host_context &host) {
    if (!host.master_clock) return false;
    if (has_start)
        return pio_bind_buttons(pio.controller, buttons,
            {"up", "down", "left", "right", "1", "2", "start"});
    return pio_bind_buttons(pio.controller, buttons, {"up", "down", "left", "right", "1", "2"});
}

void SMSGG_gamepad::detach() {
    buttons.clear();
}

u8 SMSGG_gamepad::read()
{
    latch();
    return (pins.up) | (pins.down << 1) | (pins.left << 2) | (pins.right << 3) | (pins.tl << 4) | (pins.tr << 5) | 0x40;
}

void SMSGG_gamepad::latch()
{
    physical_io_device &p = pio;
    if (p.connected) {
#define B_GET(button, num) pins.button = buttons.at(num)->state ^ 1
        B_GET(up, 0);
        B_GET(down, 1);
        B_GET(left, 2);
        B_GET(right, 3);
        B_GET(tr, 4);
        B_GET(tl, 5);
        if (variant == jsm::systems::GG) {
            B_GET(start, 6);
        }
#undef B_GET
    }
    else {
        pins.up = 1;
        pins.down = 1;
        pins.left = 1;
        pins.right = 1;
        pins.tr = 1;
        pins.tl = 1;
    }
}

namespace smsgg_controller_device
{

void *create(void *context, device_instance_id instance_id) {
    return new SMSGG_gamepad(instance_id, false);
}

void release(void *context, void *device) {
    delete static_cast<SMSGG_gamepad *>(device);
}

void power_on(void *device) {
    auto &controller = *static_cast<SMSGG_gamepad *>(device);
    controller.pio.enabled = controller.pio.connected;
}

void power_off(void *device) {
    auto &controller = *static_cast<SMSGG_gamepad *>(device);
    controller.pio.enabled = false;
    controller.pins = {};
}

attachment_endpoint_binding bind_endpoint(void *device) {
    return {
        .object = device,
        .operations = &smsgg_de9_operations,
    };
}

void *bind_hid(void *device) {
    return &static_cast<SMSGG_gamepad *>(device)->pio;
}

}
