#pragma once

#include "helpers/int.h"
#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"
#include "component/controller/sega_de9.h"

namespace genesis {
struct c6button_inputs {
    u32 a, b, c, x, y, z, start, mode, up, down, left, right;
};

struct c6button {
    explicit c6button(device_instance_id instance_id);

    physical_io_device pio{};
    u32 select{};

    u64 timeout_at{}, counter{};
    u64 *master_clock{};
    u64 timeout_cycles{};
    c6button_inputs input_buffer{};
    std::vector<HID_digital_button *> buttons{};

    bool attach(const sega_de9_host_context &host);
    void detach();
    void latch();
    u8 read_data();
    void write_data(u8 data);
};

namespace controller_device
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

extern const sega_de9_device_operations genesis6_de9_operations;
