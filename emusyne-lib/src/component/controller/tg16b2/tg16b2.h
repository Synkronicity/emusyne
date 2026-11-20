//
// Created by . on 7/13/25.
//

#pragma once

#include "component/controller/tg16_controller_interface.h"
#include "helpers/hardware_catalog.h"
#include "helpers/int.h"
#include "helpers/physical_io.h"
namespace TG16 {

struct controller_2button {
    explicit controller_2button(device_instance_id instance_id);

    physical_io_device pio{};
    std::vector<HID_digital_button *> buttons{};
    u32 sel{}, clr{};

    bool attach();
    void detach();
    u8 read_data();
    void write_data(u8 val);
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

extern const tg16_controller_operations tg16_2button_operations;
