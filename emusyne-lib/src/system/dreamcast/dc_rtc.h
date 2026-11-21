#pragma once

#include "helpers/int.h"
#include "helpers/physical_io.h"

namespace DREAMCAST {
struct core;

struct RTC {
    explicit RTC(core *parent) : bus(parent) {}
    void sync();
    rtc_datetime seed_datetime();
    void sync_aica();

    core *bus;
    bool seeded{};
    u32 base{};
};
}
