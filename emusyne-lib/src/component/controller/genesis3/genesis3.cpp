#include "genesis3.h"

#include "helpers/serialize/serialize.h"

namespace
{

bool genesis3_de9_attach(void *device, const sega_de9_host_context &host) {
    return static_cast<genesis::c3button *>(device)->attach(host);
}

void genesis3_de9_detach(void *device) {
    static_cast<genesis::c3button *>(device)->detach();
}

u8 genesis3_de9_read(void *device) {
    auto *controller = static_cast<genesis::c3button *>(device);
    controller->latch();
    return controller->read_data();
}

void genesis3_de9_write(void *device, u8 value) {
    static_cast<genesis::c3button *>(device)->write_data(value);
}

physical_io_device *genesis3_de9_physical_io(void *device) {
    return &static_cast<genesis::c3button *>(device)->pio;
}

constexpr sega_de9_device_operations genesis3_de9_operations{
    .attach = genesis3_de9_attach,
    .detach = genesis3_de9_detach,
    .read = genesis3_de9_read,
    .write = genesis3_de9_write,
    .physical_io = genesis3_de9_physical_io,
};

}

namespace genesis {

c3button::c3button(device_instance_id instance_id) {
    pio.init(HID_CONTROLLER, false, false, true, true);
    snprintf(pio.controller.name, sizeof(pio.controller.name), "Sega Three-Button Controller");
    pio.id = static_cast<u32>(instance_id);

    JSM_CONTROLLER &controller = pio.controller;
    pio_new_button(&controller, "up", DBCID_co_up);
    pio_new_button(&controller, "down", DBCID_co_down);
    pio_new_button(&controller, "left", DBCID_co_left);
    pio_new_button(&controller, "right", DBCID_co_right);
    pio_new_button(&controller, "a", DBCID_co_fire1);
    pio_new_button(&controller, "b", DBCID_co_fire2);
    pio_new_button(&controller, "c", DBCID_co_fire3);
    pio_new_button(&controller, "start", DBCID_co_start);
}

bool c3button::attach(const sega_de9_host_context &host) {
    if (!host.master_clock) return false;
    return pio_bind_buttons(pio.controller, buttons,
        {"up", "down", "left", "right", "a", "b", "c", "start"});
}

void c3button::detach() {
    buttons.clear();
    select = 0;
}

void c3button::latch()
{
#define B_GET(button, num) input_buffer.button = buttons.at(num)->state
    B_GET(up, 0);
    B_GET(down, 1);
    B_GET(left, 2);
    B_GET(right, 3);
    B_GET(a, 4);
    B_GET(b, 5);
    B_GET(c, 6);
    B_GET(start, 7);
#undef B_GET
}

u8 c3button::read_data() const
{
    u8 out = 0;
#define B_GET(name, shift) out |= input_buffer.name << shift
    if (!select) {
        B_GET(up, 0);
        B_GET(down, 1);
        out |= 0b1100;
        B_GET(a, 4);
        B_GET(start, 5);
    } else {
        B_GET(up, 0);
        B_GET(down, 1);
        B_GET(left, 2);
        B_GET(right, 3);
        B_GET(b, 4);
        B_GET(c, 5);
    }
#undef B_GET
    return out ^ 0x3f;
}

void c3button::write_data(u8 val)
{
    select = (val >> 6) & 1;
}

namespace controller3_device
{

void *create(void *context, device_instance_id instance_id) {
    return new c3button(instance_id);
}

void release(void *context, void *device) {
    delete static_cast<c3button *>(device);
}

void power_on(void *device) {
    auto &controller = *static_cast<c3button *>(device);
    controller.pio.enabled = controller.pio.connected;
}

void power_off(void *device) {
    auto &controller = *static_cast<c3button *>(device);
    controller.detach();
    controller.input_buffer = {};
    controller.pio.enabled = false;
}

void serialize(void *device, serialized_state &state) {
    auto &controller = *static_cast<c3button *>(device);
    Sadd(state, &controller.select, sizeof(controller.select));
    Sadd(state, &controller.input_buffer, sizeof(controller.input_buffer));
}

bool deserialize(void *device, serialized_state &state, u32 version) {
    if (version != 1) return false;
    auto &controller = *static_cast<c3button *>(device);
    Sload(state, &controller.select, sizeof(controller.select));
    Sload(state, &controller.input_buffer, sizeof(controller.input_buffer));
    return true;
}

attachment_endpoint_binding bind_endpoint(void *device) {
    return {
        .object = device,
        .operations = &genesis3_de9_operations,
    };
}

void *bind_hid(void *device) {
    return &static_cast<c3button *>(device)->pio;
}

}

}
