#pragma once

#include "component/controller/tg16_controller_interface.h"
#include "helpers/hardware_catalog.h"
#include "helpers/int.h"

namespace TG16 {

struct controllerport {
    void connect(void *device, const tg16_controller_operations *operations);
    u8 read_data();
    void write_data(u8 val);

    void *device{};
    const tg16_controller_operations *operations{};
};

attachment_port_binding bind_console_port(void *device, catalog_id port_id);

}
