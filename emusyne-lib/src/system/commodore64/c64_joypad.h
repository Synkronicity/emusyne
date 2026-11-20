//
// Created by . on 5/22/26.
//

#pragma once

#include "helpers/hardware_catalog.h"
#include "helpers/int.h"
#include "helpers/physical_io.h"

namespace C64 {

struct JOYSTICK {
    explicit JOYSTICK(device_instance_id instance_id);

    physical_io_device pio{};
    std::vector<HID_digital_button *> buttons{};
    bool attach();
    void detach();
    u8 pin_state();
};

struct JOYPORT {
    JOYSTICK *attached{};
    u8 pin_state() const;
};

attachment_port_binding bind_joystick_port(void *device, catalog_id port_id);

namespace joystick_device
{

void *create(void *context, device_instance_id instance_id);
void release(void *context, void *device);
void power_on(void *device);
void power_off(void *device);
attachment_endpoint_binding bind_endpoint(void *device);
void *bind_hid(void *device);

}

} // namespace C64
