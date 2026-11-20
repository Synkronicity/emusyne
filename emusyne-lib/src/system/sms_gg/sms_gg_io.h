#pragma once

#include "component/controller/sms/sms_gamepad.h"
#include "helpers/int.h"
#include "helpers/sys_interface.h"

namespace SMSGG{
struct core;

struct controller_port {
    core *bus;
    explicit controller_port(core* bus_in) : bus(bus_in) {}
    void reset();
    jsm::systems variant{};
    u32 which{};
    u32 read();
    void init(jsm::systems variant, u32 which);

    u32 TR_level{};
    u32 TH_level{};
    u32 TR_direction{};
    u32 TH_direction{};

    void *attached_device{};
    const sega_de9_device_operations *attached_operations{};
    void connect(void *device, const sega_de9_device_operations *operations);
};

attachment_port_binding bind_controller_port(void *device, catalog_id port_id);

}
