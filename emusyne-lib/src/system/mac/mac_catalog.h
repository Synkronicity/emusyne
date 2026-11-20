#pragma once

#include "helpers/hardware_configuration.h"
#include "helpers/sys_interface.h"

bool register_mac_hardware(hardware_catalog &catalog, catalog_error &error);
bool mac_system_config_from_request(const machine_construction_request &request, system_config &config,
    configuration_error &error);
