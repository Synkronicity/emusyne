//
// Created by . on 5/9/25.
//

#pragma once

#include "helpers/int.h"
#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"

struct SNES_joypad_inputs {
    u32 a, b, x, y, l, r, start, select, up, down, left, right;
};

struct SNES_joypad {
    explicit SNES_joypad(device_instance_id instance_id);

    SNES_joypad_inputs input_buffer{};
    physical_io_device pio{};
    std::vector<HID_digital_button *> buttons{};

    u32 counter{}, latched{};

    bool attach();
    void detach();
    void latch(u32 val);
    u32 data();
};

namespace snes_controller_device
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
