#pragma once

#include "helpers/hardware_catalog.h"
#include "helpers/int.h"

struct physical_io_device;

struct sega_de9_host_context {
    u64 *master_clock{};
    u64 master_cycles_per_second{};
};

struct sega_de9_device_operations {
    bool (*attach)(void *device, const sega_de9_host_context &host){};
    void (*detach)(void *device){};
    u8 (*read)(void *device){};
    void (*write)(void *device, u8 value){};
    physical_io_device *(*physical_io)(void *device){};
};

inline constexpr attachment_contract_description sega_de9_attachment_contract{
    .id = {"sega.de9.controller"}, .label = "Sega DE-9 controller port",
};
