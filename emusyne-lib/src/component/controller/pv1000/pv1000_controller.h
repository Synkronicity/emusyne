#pragma once

#include "helpers/int.h"
#include "helpers/hardware_catalog.h"
#include "helpers/sys_interface.h"

struct CASIO_PV1000_controller {
    explicit CASIO_PV1000_controller(device_instance_id instance_id);

    u8 read();
    void write(u8 val);
    bool attach();
    void detach();

    bool connected{};
    u32 num{};
    physical_io_device pio{};
    std::vector<HID_digital_button *> buttons{};

    struct {
        u32 input{};
    } io{};
};

namespace pv1000_controller_device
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
