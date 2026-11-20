//
// Created by . on 5/12/26.
//

#include "ng_bus.h"
#include "component/controller/neogeo4/neogeo4.h"

namespace NEOGEO {

namespace
{

bool attach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller_port *>(port_object);
    auto *controller = static_cast<controller_4button *>(endpoint.object);
    if (!port || !controller || (port->device && port->device != controller)) return false;
    if (!controller->attach()) return false;
    port->connect(CK_4BUTTON, controller);
    controller->pio.connected = true;
    controller->pio.enabled = true;
    return true;
}

void detach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller_port *>(port_object);
    auto *controller = static_cast<controller_4button *>(endpoint.object);
    if (!port || port->device != controller) return;
    port->connect(CK_NONE, nullptr);
    controller->detach();
    controller->pio.connected = false;
    controller->pio.enabled = false;
}

}

controller_port::controller_port(core *parent) :
bus(parent) {

}

void controller_port::connect(controller_kinds in_kind, void *ptr) {
    kind = in_kind;
    device = ptr;
}

void controller_port::write_outputs(u8 data) const {
    switch (kind) {
        case CK_NONE:
            return;
        case CK_4BUTTON:
            static_cast<controller_4button *>(device)->write_outputs(data);
            return;
    }
    NOGOHERE;
}

u8 controller_port::read_controls() const {
    switch (kind) {
        case CK_NONE:
            return 3;
        case CK_4BUTTON:
            return static_cast<controller_4button *>(device)->read_controls() & 3;
    }
    NOGOHERE;
}


u8 controller_port::read_buttons() const {
    switch (kind) {
        case CK_NONE:
            return 0xFF;
        case CK_4BUTTON:
            return static_cast<controller_4button *>(device)->read_buttons();
    }
    NOGOHERE;
}

attachment_port_binding bind_controller_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_controller,
        .detach = detach_controller,
    };
    auto *console = static_cast<core *>(device);
    controller_port *port = nullptr;
    if (port_id == catalog_id{"controller.1"}) port = &console->controllerport1;
    if (port_id == catalog_id{"controller.2"}) port = &console->controllerport2;
    return {
        .object = port,
        .operations = port ? &operations : nullptr,
    };
}

}
