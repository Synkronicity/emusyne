#pragma once

#include "helpers/int.h"

struct physical_io_device;

struct tg16_controller_operations {
    bool (*attach)(void *device){};
    void (*detach)(void *device){};
    u8 (*read)(void *device){};
    void (*write)(void *device, u8 value){};
    physical_io_device *(*physical_io)(void *device){};
};
