#pragma once

#include "helpers/hardware_configuration.h"
#include "helpers/sys_interface.h"

bool register_cosmac_vip_hardware(hardware_catalog &catalog, catalog_error &error);
bool cosmac_vip_system_config_from_request(const machine_construction_request &request,
    system_config &config, configuration_error &error);
