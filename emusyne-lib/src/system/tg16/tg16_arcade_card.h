#pragma once
#include "helpers/int.h"

namespace TG16 {

// Arcade Card RAM is accessed through four address generators, not a flat bank.
struct arcade_card {
    struct port {
        u32 base{};
        u16 offset{}, increment{};
        u8 control{};

        u32 indexed_base() const;
        u32 address() const;
        void advance();
    } ports[4]{};

    u8 ram[0x200000]{};
    u32 shift_value{};
    u8 shift_count{}, rotate_count{};

    void reset();
    u8 read(u8 reg, bool has_effect = true);
    void write(u8 reg, u8 value);
};
}
