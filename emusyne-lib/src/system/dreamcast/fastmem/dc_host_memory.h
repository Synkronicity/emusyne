#pragma once

#include "helpers/int.h"

namespace DREAMCAST {
struct core;

struct HOST_MEMORY {
    explicit HOST_MEMORY(core *parent) : bus(parent) {}
    bool bring_up_fastmem();
    void relayout_mmu();

    core *bus;
    u8 wince_tlb_mode{2};
    u8 ti_lazy_mode{2};
    bool disc_wince_approved{};
    char disc_product_id[16]{}; // IP.BIN product number, offset 0x40, 10 chars
    bool want_hostmem{true};
    bool want_sq_burst{true};
    bool want_premap{true};
};
}
