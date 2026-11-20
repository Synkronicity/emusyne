#pragma once

#include "helpers/int.h"
#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"

namespace NEOGEO {
struct controller_4button {
    explicit controller_4button(device_instance_id instance_id);

    [[nodiscard]] u8 read_controls() const;
    [[nodiscard]] u8 read_buttons() const;
    void write_outputs(u8 val);
    bool attach();
    void detach();

    physical_io_device pio{};
    std::vector<HID_digital_button *> buttons{};
};

namespace controller_device
{

void *create(void *context, device_instance_id instance_id);
void release(void *context, void *device);
void power_on(void *device);
void power_off(void *device);
attachment_endpoint_binding bind_endpoint(void *device);
void *bind_hid(void *device);

}

}
