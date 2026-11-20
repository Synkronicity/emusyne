#pragma once

#include "helpers/hardware_catalog.h"

namespace PS1::SIO::peripheral_device
{

void *create_digital_controller(void *context, device_instance_id instance_id);
void *create_analog_controller(void *context, device_instance_id instance_id);
void release_controller(void *context, void *device);
void power_on_controller(void *device);
void power_off_controller(void *device);
void serialize_controller(void *device, serialized_state &state);
bool deserialize_controller(void *device, serialized_state &state, u32 version);
attachment_endpoint_binding bind_controller_endpoint(void *device);
void *bind_controller_hid(void *device);

void *create_memory_card(void *context, device_instance_id instance_id);
void release_memory_card(void *context, void *device);
void power_on_memory_card(void *device);
void power_off_memory_card(void *device);
void serialize_memory_card(void *device, serialized_state &state);
bool deserialize_memory_card(void *device, serialized_state &state, u32 version);
attachment_endpoint_binding bind_memory_card_endpoint(void *device);
void *bind_memory_card_hid(void *device);

}
