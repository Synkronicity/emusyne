#pragma once

#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"

namespace apple2
{

struct joystick_device {
    explicit joystick_device(device_instance_id instance_id);

    physical_io_device pio{};
    std::vector<HID_digital_button *> buttons{};
};

namespace joystick_factory
{

void *create(void *context, device_instance_id instance_id);
void release(void *context, void *device);
void power_on(void *device);
void power_off(void *device);
attachment_endpoint_binding bind_endpoint(void *device);
void *bind_hid(void *device);

}

}
