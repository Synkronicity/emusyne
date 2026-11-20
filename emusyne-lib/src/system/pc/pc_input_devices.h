#pragma once

#include "helpers/hardware_catalog.h"

namespace pc_device
{

void *create_at_keyboard(void *context, device_instance_id instance_id);
void release_at_keyboard(void *context, void *device);
void power_on_at_keyboard(void *device);
void power_off_at_keyboard(void *device);
attachment_endpoint_binding bind_at_keyboard_endpoint(void *device);
void *bind_at_keyboard_hid(void *device);

void *create_serial_mouse(void *context, device_instance_id instance_id);
void release_serial_mouse(void *context, void *device);
void power_on_serial_mouse(void *device);
void power_off_serial_mouse(void *device);
attachment_endpoint_binding bind_serial_mouse_endpoint(void *device);
void *bind_serial_mouse_hid(void *device);

void *create_ps2_mouse(void *context, device_instance_id instance_id);
void release_ps2_mouse(void *context, void *device);
void power_on_ps2_mouse(void *device);
void power_off_ps2_mouse(void *device);
attachment_endpoint_binding bind_ps2_mouse_endpoint(void *device);
void *bind_ps2_mouse_hid(void *device);

void *create_gameport_joystick(void *context, device_instance_id instance_id);
void release_gameport_joystick(void *context, void *device);
void power_on_gameport_joystick(void *device);
void power_off_gameport_joystick(void *device);
attachment_endpoint_binding bind_gameport_joystick_endpoint(void *device);
void *bind_gameport_joystick_hid(void *device);

}
