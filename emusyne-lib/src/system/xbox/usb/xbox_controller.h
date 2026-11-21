#pragma once
#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"
#include "component/usb/hub.h"
#include "xbox_memory_unit.h"
#include "xbox_xid.h"

namespace XBOX { struct core; }
namespace XBOX::USB {
struct controller;
// One of a controller's two expansion slots (top A, bottom B): the hub's ports 2 and 3.
struct expansion_slot {
    controller *owner{};
    u8 index{};
};
// An Xbox controller: the gamepad function wired to the hub's port 1. The XAPI binds hubs by
// class.
struct controller {
    struct slot_hub final : ::USB::hub {
        controller *owner{};
        slot_hub() : hub(0x045e, 0x0288, 3, 0x02, true) {}
        void start_of_frame() override;
    };
    slot_hub hub;
    gamepad pad;
    physical_io_device hid{};
    std::array<expansion_slot, 2> slot_ports{};
    // The console port (1-4) names the memory units in the slots: port 1's are "1A" and "1B".
    std::array<memory_unit *, 2> slots{};
    u8 console_port{};
    explicit controller(u32 instance);
    void refresh_slots();
    void name_slots();
};
// A front controller port: the port of the console's internal hub it is wired to.
struct controller_port {
    XBOX::core *board{};
    u8 hub_port{};
    controller *plugged{};
};
attachment_port_binding bind_controller_port(void *console, catalog_id port_id);
namespace DEVICE {
void *create_controller(void *context, device_instance_id instance_id);
void release_controller(void *context, void *device);
void power_on_controller(void *device);
void power_off_controller(void *device);
attachment_endpoint_binding bind_controller_endpoint(void *device);
attachment_port_binding bind_controller_slot(void *device, catalog_id port_id);
void *bind_controller_hid(void *device);
void *create_memory_unit(void *context, device_instance_id instance_id);
void release_memory_unit(void *context, void *device);
void power_on_memory_unit(void *device);
void power_off_memory_unit(void *device);
attachment_endpoint_binding bind_memory_unit_endpoint(void *device);
void *bind_memory_unit_storage(void *device);
}
}
