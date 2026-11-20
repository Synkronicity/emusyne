
#include "tg16_controllerport.h"
#include "helpers/physical_io.h"
#include "tg16_bus.h"

namespace TG16 {

void controllerport::connect(void *in_device, const tg16_controller_operations *in_operations) {
    device = in_device;
    operations = in_device ? in_operations : nullptr;
}

u8 controllerport::read_data()
{
    return device && operations && operations->read ? operations->read(device) : 0x0f;
}

void controllerport::write_data(u8 val)
{
    if (device && operations && operations->write) operations->write(device, val);
}

namespace
{

bool attach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controllerport *>(port_object);
    auto *operations = static_cast<const tg16_controller_operations *>(endpoint.operations);
    if (!port || !endpoint.object || !operations || (port->device && port->device != endpoint.object)) return false;
    physical_io_device *pio = operations->physical_io ? operations->physical_io(endpoint.object) : nullptr;
    if (operations->attach && !operations->attach(endpoint.object)) return false;
    port->connect(endpoint.object, operations);
    if (pio) {
        pio->connected = true;
        pio->enabled = true;
    }
    return true;
}

void detach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controllerport *>(port_object);
    auto *operations = static_cast<const tg16_controller_operations *>(endpoint.operations);
    if (!port || port->device != endpoint.object || port->operations != operations) return;
    physical_io_device *pio = operations->physical_io ? operations->physical_io(endpoint.object) : nullptr;
    port->connect(nullptr, nullptr);
    if (operations->detach) operations->detach(endpoint.object);
    if (pio) {
        pio->connected = false;
        pio->enabled = false;
    }
}

}

attachment_port_binding bind_console_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_controller,
        .detach = detach_controller,
    };
    auto *console = static_cast<core *>(device);
    if (port_id != catalog_id{"controller"}) return {};
    return {
        .object = &console->controller_port,
        .operations = &operations,
    };
}

}
