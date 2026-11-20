#pragma once

#include "component/controller/tg16_controller_interface.h"
#include "helpers/hardware_catalog.h"

namespace TG16
{

struct multitap {
    static constexpr u32 max_controllers = 4;

    struct slot {
        void *device{};
        const tg16_controller_operations *operations{};
    } controllers[max_controllers]{};

    u32 counter{};
    u32 previous_select{};
    u32 previous_clear{};

    u8 read_data();
    void write_data(u8 value);
};

namespace multitap_device
{

void *create(void *context, device_instance_id instance_id);
void release(void *context, void *device);
void power_on(void *device);
void power_off(void *device);
void serialize(void *device, serialized_state &state);
bool deserialize(void *device, serialized_state &state, u32 version);
attachment_endpoint_binding bind_endpoint(void *device);
attachment_port_binding bind_port(void *device, catalog_id port_id);

}

}

extern const tg16_controller_operations tg16_multitap_operations;
