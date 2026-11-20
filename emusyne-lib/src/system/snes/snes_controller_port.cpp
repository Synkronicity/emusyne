//
// Created by . on 5/9/25.
//

#include "snes_controller_port.h"
#include "snes_bus.h"
#include "component/controller/snes/snes_joypad.h"
namespace SNES::controller {

namespace
{

bool attach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller::port *>(port_object);
    auto *controller = static_cast<SNES_joypad *>(endpoint.object);
    if (!port || !controller || (port->ptr && port->ptr != controller)) return false;
    if (!controller->attach()) return false;
    port->connect(kinds::standard, controller);
    controller->pio.connected = true;
    controller->pio.enabled = true;
    return true;
}

void detach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller::port *>(port_object);
    auto *controller = static_cast<SNES_joypad *>(endpoint.object);
    if (!port || port->ptr != controller) return;
    port->connect(kinds::none, nullptr);
    controller->detach();
    controller->pio.connected = false;
    controller->pio.enabled = false;
}

}

void port::latch(u8 val)
{
    switch (kind) {
        case kinds::none:
            return;
        case kinds::standard: {
            SNES_joypad *jp = static_cast<SNES_joypad *>(ptr);
            return jp->latch(val); }
        default:
            printf("\nUNKNOWN CONTROLLER KIND! DEATH!");
            return;
        }
}

u8 port::data()
{
    switch (kind) {
        case kinds::none:
            return 0;
        case kinds::standard: {
            SNES_joypad *jp = static_cast<SNES_joypad *>(ptr);
            return jp->data(); }
        default:
            printf("\nUNKNOWN CONTROLLER KINd2!");
            return 0;
    }
}

void port::connect(kinds in_kind, void *in_ptr)
{
    kind = in_kind;
    ptr = in_ptr;
}

attachment_port_binding bind_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_controller,
        .detach = detach_controller,
    };
    auto *console = static_cast<SNES::core *>(device);
    port *controller_port = nullptr;
    if (port_id == catalog_id{"controller.1"}) controller_port = &console->r5a22.controller_port1;
    if (port_id == catalog_id{"controller.2"}) controller_port = &console->r5a22.controller_port2;
    return {
        .object = controller_port,
        .operations = controller_port ? &operations : nullptr,
    };
}

}
