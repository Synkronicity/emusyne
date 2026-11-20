#pragma once

#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"

namespace mac_device
{

void initialize_keyboard(JSM_KEYBOARD &keyboard);
i32 m0110_scancode(JKEYS key);

void *create_m0110_keyboard(void *context, device_instance_id instance_id);
void release_m0110_keyboard(void *context, void *device);
void power_on_m0110_keyboard(void *device);
void power_off_m0110_keyboard(void *device);
attachment_endpoint_binding bind_m0110_keyboard_endpoint(void *device);
void *bind_m0110_keyboard_hid(void *device);

void *create_classic_mouse(void *context, device_instance_id instance_id);
void release_classic_mouse(void *context, void *device);
void power_on_classic_mouse(void *device);
void power_off_classic_mouse(void *device);
attachment_endpoint_binding bind_classic_mouse_endpoint(void *device);
void *bind_classic_mouse_hid(void *device);

void *create_adb_keyboard(void *context, device_instance_id instance_id);
void release_adb_keyboard(void *context, void *device);
void power_on_adb_keyboard(void *device);
void power_off_adb_keyboard(void *device);
attachment_endpoint_binding bind_adb_keyboard_endpoint(void *device);
void *bind_adb_keyboard_hid(void *device);

void *create_adb_mouse(void *context, device_instance_id instance_id);
void release_adb_mouse(void *context, void *device);
void power_on_adb_mouse(void *device);
void power_off_adb_mouse(void *device);
attachment_endpoint_binding bind_adb_mouse_endpoint(void *device);
void *bind_adb_mouse_hid(void *device);

}
