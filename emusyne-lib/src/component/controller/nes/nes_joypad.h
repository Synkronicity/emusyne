#pragma once

#include "helpers/hardware_catalog.h"
#include "helpers/int.h"
#include "helpers/physical_io.h"

struct nespad_inputs {
    nespad_inputs() = default;
    u32 a{}, b{}, start{}, select{}, up{}, down{}, left{}, right{};
};

struct NES_joypad {
    explicit NES_joypad(device_instance_id instance_id);

    u32 counter{}, latched{}, joynum{};
    nespad_inputs input_buffer{};
    physical_io_device pio{};
    std::vector<HID_digital_button *> buttons{};

    bool attach();
    void detach();
    void latch(u32 what);
    u32 data();
};

namespace nes_controller_device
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
