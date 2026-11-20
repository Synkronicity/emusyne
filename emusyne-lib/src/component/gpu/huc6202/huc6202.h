#pragma once

#include "helpers/int.h"

namespace HUC6270 { struct chip; }

namespace HUC6202 {

struct chip {
    explicit chip(HUC6270::chip *vdc0_in, HUC6270::chip *vdc1_in) : vdc0(vdc0_in), vdc1(vdc1_in) {}
    void reset();
    u8 read(u32 addr, u8 old, bool has_effect = true);
    template<bool do_debug> void write(u32 addr, u8 val);
    template<bool do_debug> void store(u32 port, u8 val);
    u32 mix(u32 dot);

    HUC6270::chip *vdc0, *vdc1;

    struct {
        struct {
            u8 vdc0_en{1};
            u8 vdc1_en{};
            u8 priority{};
        } win[4]{};
        u16 window[2]{};
        u8 select{};
    } io{};
};

}
