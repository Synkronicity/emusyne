#pragma once

#include "component/controller/sega_de9.h"
#include "helpers/hardware_catalog.h"
#include "helpers/int.h"
#include "helpers/physical_io.h"

namespace genesis {

struct c3button_inputs {
    u32 a{}, b{}, c{}, start{}, up{}, down{}, left{}, right{};
};

struct c3button {
    explicit c3button(device_instance_id instance_id);

    physical_io_device pio{};
    std::vector<HID_digital_button *> buttons{};
    u32 select{};
    c3button_inputs input_buffer{};

    bool attach(const sega_de9_host_context &host);
    void detach();
    void latch();
    u8 read_data() const;
    void write_data(u8 val);
};

namespace controller3_device
{

void *create(void *context, device_instance_id instance_id);
void release(void *context, void *device);
void power_on(void *device);
void power_off(void *device);
void serialize(void *device, serialized_state &state);
bool deserialize(void *device, serialized_state &state, u32 version);
attachment_endpoint_binding bind_endpoint(void *device);
void *bind_hid(void *device);

}

}
