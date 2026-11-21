#pragma once

#include "helpers/hardware_catalog.h"

namespace DREAMCAST::PERIPHERAL::DEVICE
{

void *create_controller(void *context, device_instance_id instance_id);
void release_controller(void *context, void *device);
void power_on_controller(void *device);
void power_off_controller(void *device);
attachment_endpoint_binding bind_controller_endpoint(void *device);
attachment_port_binding bind_controller_port(void *device, catalog_id port_id);
void *bind_controller_hid(void *device);

void *create_keyboard(void *context, device_instance_id instance_id);
void release_keyboard(void *context, void *device);
void power_on_keyboard(void *device);
void power_off_keyboard(void *device);
attachment_endpoint_binding bind_keyboard_endpoint(void *device);
void *bind_keyboard_hid(void *device);

void *create_mouse(void *context, device_instance_id instance_id);
void release_mouse(void *context, void *device);
void power_on_mouse(void *device);
void power_off_mouse(void *device);
attachment_endpoint_binding bind_mouse_endpoint(void *device);
void *bind_mouse_hid(void *device);

void *create_gun(void *context, device_instance_id instance_id);
void release_gun(void *context, void *device);
void power_on_gun(void *device);
void power_off_gun(void *device);
attachment_endpoint_binding bind_gun_endpoint(void *device);
void *bind_gun_hid(void *device);

void *create_vmu(void *context, device_instance_id instance_id);
void release_vmu(void *context, void *device);
void power_on_vmu(void *device);
void power_off_vmu(void *device);
attachment_endpoint_binding bind_vmu_endpoint(void *device);
void *bind_vmu_storage(void *device);
void *bind_vmu_display(void *device);
void *bind_vmu_rtc(void *device);

void *create_rumble(void *context, device_instance_id instance_id);
void release_rumble(void *context, void *device);
void power_on_rumble(void *device);
void power_off_rumble(void *device);
attachment_endpoint_binding bind_rumble_endpoint(void *device);

}
