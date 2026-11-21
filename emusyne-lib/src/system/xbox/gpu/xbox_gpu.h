#pragma once
#include "helpers/int.h"
#include "pci.h"
#include "../xbox_agp.h"

namespace XBOX {
struct core;

struct GPU_PORT {
    explicit GPU_PORT(core *parent) : bus(parent) {}
    bool config_read(u8 offset, u32 &value);
    bool config_write(u8 offset, u32 value, u32 mask);
    void bind();
    void coherent_write(u32 offset, const void *data, u32 size);

    core *bus;
    NV2A::pci_config pci;
    AGP::port agp;
};
}
