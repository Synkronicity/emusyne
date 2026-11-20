#pragma once

#include "helpers/hardware_catalog.h"
#include "helpers/int.h"
#include "helpers/physical_io.h"

namespace atari2600 {

struct CONTROLLER_INPUTS {
    u32 fire{}, up{}, down{}, left{}, right{};
};

struct CONTROLLER {
    bool connected{};
    physical_io_device pio{};
    std::vector<HID_digital_button *> buttons{};
    bool attach();
    void detach();
    void latch();
    void setup(u32 num, const char *name);
    CONTROLLER_INPUTS inputs{};
    u8 read_SWCHA();
    u8 read_INPT();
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
