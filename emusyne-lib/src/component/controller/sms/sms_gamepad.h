#pragma once

#include "helpers/int.h"
#include "helpers/hardware_catalog.h"
#include "helpers/sys_interface.h"
#include "component/controller/sega_de9.h"

struct SMSGG_gamepad {
    explicit SMSGG_gamepad(device_instance_id instance_id, bool start_button);

    struct SMSGG_gamepad_pins { u8 tr{1}, th{1}, tl{1}, up{1}, down{1}, left{1}, right{1}, start{1}; } pins{};
    u32 num{};
    jsm::systems variant{};
    physical_io_device pio{};
    std::vector<HID_digital_button *> buttons{};
    bool has_start{};

    bool attach(const sega_de9_host_context &host);
    void detach();
    u8 read();
    void latch();
};

namespace smsgg_controller_device
{

void *create(void *context, device_instance_id instance_id);
void release(void *context, void *device);
void power_on(void *device);
void power_off(void *device);
attachment_endpoint_binding bind_endpoint(void *device);
void *bind_hid(void *device);

}

extern const sega_de9_device_operations smsgg_de9_operations;
