#include <cstring>
#include <cstdio>

#include "genesis6.h"
#include "helpers/serialize/serialize.h"

static bool genesis6_de9_attach(void *device, const sega_de9_host_context &host) {
    return static_cast<genesis::c6button *>(device)->attach(host);
}

static void genesis6_de9_detach(void *device) {
    static_cast<genesis::c6button *>(device)->detach();
}

static u8 genesis6_de9_read(void *device) {
    auto *controller = static_cast<genesis::c6button *>(device);
    controller->latch();
    return controller->read_data();
}

static void genesis6_de9_write(void *device, u8 value) {
    static_cast<genesis::c6button *>(device)->write_data(value);
}

static physical_io_device *genesis6_de9_physical_io(void *device) {
    return &static_cast<genesis::c6button *>(device)->pio;
}

const sega_de9_device_operations genesis6_de9_operations{
    .attach = genesis6_de9_attach,
    .detach = genesis6_de9_detach,
    .read = genesis6_de9_read,
    .write = genesis6_de9_write,
    .physical_io = genesis6_de9_physical_io,
};

namespace genesis {

c6button::c6button(device_instance_id instance_id) {
    pio.init(HID_CONTROLLER, false, false, true, true);
    snprintf(pio.controller.name, sizeof(pio.controller.name), "Sega Six-Button Controller");
    pio.id = static_cast<u32>(instance_id);

    JSM_CONTROLLER *cnt = &pio.controller;

    // up down left right a b start select. in that order
    pio_new_button(cnt, "up", DBCID_co_up);
    pio_new_button(cnt, "down", DBCID_co_down);
    pio_new_button(cnt, "left", DBCID_co_left);
    pio_new_button(cnt, "right", DBCID_co_right);
    pio_new_button(cnt, "a", DBCID_co_fire1);
    pio_new_button(cnt, "b", DBCID_co_fire2);
    pio_new_button(cnt, "c", DBCID_co_fire3);
    pio_new_button(cnt, "x", DBCID_co_fire4);
    pio_new_button(cnt, "y", DBCID_co_fire5);
    pio_new_button(cnt, "z", DBCID_co_fire6);
    pio_new_button(cnt, "start", DBCID_co_start);
    pio_new_button(cnt, "mode", DBCID_co_select);
}

bool c6button::attach(const sega_de9_host_context &host) {
    if (!pio_bind_buttons(pio.controller, buttons,
        {"up", "down", "left", "right", "a", "b", "c", "x", "y", "z", "start", "mode"}))
        return false;
    master_clock = host.master_clock;
    timeout_cycles = host.master_cycles_per_second * 16 / 10000;
    select = 0;
    counter = 0;
    timeout_at = 0;
    return true;
}

void c6button::detach() {
    master_clock = nullptr;
    buttons.clear();
    select = 0;
    counter = 0;
    timeout_at = 0;
}

void c6button::latch()
{
#define B_GET(button, num) input_buffer.button = buttons.at(num)->state
    B_GET(up, 0);
    B_GET(down, 1);
    B_GET(left, 2);
    B_GET(right, 3);
    B_GET(a, 4);
    B_GET(b, 5);
    B_GET(c, 6);
    B_GET(x, 7);
    B_GET(y, 8);
    B_GET(z, 9);
    B_GET(start, 10);
    B_GET(mode, 11);
#undef B_GET
}

u8 c6button::read_data() {
    if (master_clock && *master_clock >= timeout_at) counter = 0;
    u8 out = 0;
#define B_GET(name, shift) out |= input_buffer. name << shift

    if (select == 0) {
        switch (counter) {
            case 0:
            case 1:
            case 4:
                B_GET(up, 0);
                B_GET(down, 1);
                out |= 0b1100;
                break;
            case 2:
                out |= 0b1111;
                break;
            case 3:
                break;
        }
        B_GET(a, 4);
        B_GET(start, 5);
    } else {
        switch (counter) {
            case 0:
            case 1:
            case 2:
            case 4:
                B_GET(up, 0);
                B_GET(down, 1);
                B_GET(left, 2);
                B_GET(right, 3);
                break;
            case 3:
                B_GET(z, 0);
                B_GET(y, 1);
                B_GET(x, 2);
                B_GET(mode, 3);
        }
        B_GET(b, 4);
        B_GET(c, 5);
    }

    return out ^ 0x3F;
}

void c6button::write_data(u8 val)
{
    if (!master_clock) return;
    if (*master_clock >= timeout_at) counter = 0;

    if (!select && ((val >> 6) & 1)) {
        if (counter < 4) counter = (counter + 1) & 7;
        timeout_at = *master_clock + timeout_cycles;
    }

    select = (val >> 6) & 1;
}

namespace controller_device
{

void *create(void *context, device_instance_id instance_id) {
    return new c6button(instance_id);
}

void release(void *context, void *device) {
    delete static_cast<c6button *>(device);
}

void power_on(void *device) {
    auto &controller = *static_cast<c6button *>(device);
    controller.pio.enabled = controller.pio.connected;
}

void power_off(void *device) {
    auto &controller = *static_cast<c6button *>(device);
    controller.detach();
    controller.input_buffer = {};
    controller.pio.enabled = false;
}

void serialize(void *device, serialized_state &state) {
    auto &controller = *static_cast<c6button *>(device);
    Sadd(state, &controller.select, sizeof(controller.select));
    Sadd(state, &controller.timeout_at, sizeof(controller.timeout_at));
    Sadd(state, &controller.counter, sizeof(controller.counter));
    Sadd(state, &controller.input_buffer, sizeof(controller.input_buffer));
}

bool deserialize(void *device, serialized_state &state, u32 version) {
    if (version != 1) return false;
    auto &controller = *static_cast<c6button *>(device);
    Sload(state, &controller.select, sizeof(controller.select));
    Sload(state, &controller.timeout_at, sizeof(controller.timeout_at));
    Sload(state, &controller.counter, sizeof(controller.counter));
    Sload(state, &controller.input_buffer, sizeof(controller.input_buffer));
    return true;
}

attachment_endpoint_binding bind_endpoint(void *device) {
    return {
        .object = device,
        .operations = &genesis6_de9_operations,
    };
}

void *bind_hid(void *device) {
    return &static_cast<c6button *>(device)->pio;
}

}

}
