#pragma once

#include "helpers/hardware_catalog.h"
#include "helpers/hardware_configuration.h"
#include "helpers/sys_interface.h"

bool register_c64_hardware(hardware_catalog &catalog, catalog_error &error);
bool c64_system_config_from_request(const machine_construction_request &request,
    system_config &config, configuration_error &error);
