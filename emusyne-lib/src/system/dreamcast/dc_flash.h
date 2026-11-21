#pragma once

#include "helpers/int.h"
#include "helpers/simplebuf.h"

namespace DREAMCAST {
struct core;

struct FLASH {
    explicit FLASH(core *parent) : bus(parent) {}
    u64 read(u32 addr, u8 sz);
    void write(u32 addr, u8 val);
    void ensure_bound();
    void fixup();

    core *bus;
    simplebuf8 buf{};
    u32 state{}; // AMD/JEDEC write command FSM
    u8 *mem{};
    bool fixed{};
};
}
