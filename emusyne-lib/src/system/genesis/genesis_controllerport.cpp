
#include <cstdio>
#include <cassert>
#include <cstdlib>

#include "genesis_bus.h"

namespace genesis {

namespace
{

bool attach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller_port *>(port_object);
    auto *operations = static_cast<const sega_de9_device_operations *>(endpoint.operations);
    if (!port || !endpoint.object || !operations || (port->controller_ptr && port->controller_ptr != endpoint.object))
        return false;
    physical_io_device *pio = operations->physical_io ? operations->physical_io(endpoint.object) : nullptr;
    if (!pio) return false;

    if (operations->attach && !operations->attach(endpoint.object, port->host)) return false;
    port->connect(endpoint.object, operations);
    pio->id = port->index;
    pio->connected = true;
    pio->enabled = true;
    return true;
}

void detach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller_port *>(port_object);
    auto *operations = static_cast<const sega_de9_device_operations *>(endpoint.operations);
    if (!port || !operations || port->controller_ptr != endpoint.object) return;

    physical_io_device *pio = operations->physical_io ? operations->physical_io(endpoint.object) : nullptr;
    port->connect(nullptr, nullptr);
    if (operations->detach) operations->detach(endpoint.object);
    if (!pio) return;
    pio->connected = false;
    pio->enabled = false;
}

}

void controller_port::connect(void *ptr, const sega_de9_device_operations *operations) {
    controller_ptr = ptr;
    controller_operations = ptr ? operations : nullptr;
    data_lines = 0x7f;
    control = 0;
}

void controller_port::refresh()
{
    u16 data;
    if (!controller_ptr) {
        data = 0x7F;
    } else if (controller_operations && controller_operations->read)
        data = controller_operations->read(controller_ptr);
    else
        data = 0x7F;
    data_lines = data;
}

u16 controller_port::read_data()
{
    refresh();

    return data_lines;
}

void controller_port::write_data(u16 val)
{
    if (controller_ptr && controller_operations && controller_operations->write)
        controller_operations->write(controller_ptr, static_cast<u8>(val));
}

u16 controller_port::read_control() const
{
    return control;
}

void controller_port::write_control(u16 val)
{
    control = val & 0xFF;
    refresh();
}

attachment_port_binding bind_controller_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_controller,
        .detach = detach_controller,
    };
    auto *console = static_cast<core *>(device);
    controller_port *port = nullptr;
    if (port_id == catalog_id{"controller.1"}) port = &console->io.controller_port1;
    if (port_id == catalog_id{"controller.2"}) port = &console->io.controller_port2;
    return {
        .object = port,
        .operations = port ? &operations : nullptr,
    };
}

}
