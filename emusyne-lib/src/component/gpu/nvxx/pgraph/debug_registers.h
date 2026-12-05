#pragma once
#include "helpers/int.h"

namespace NVxx {
struct graphics_control {
    enum slot : u32 {
        debug1,
        debug3,
        debug4,
        debug5,
        debug7,
        // Driver-programmed NV20/NV2A controls whose exact field roles are unknown.
        tuning_098,
        tuning_09c,
        tuning_b80,
        tuning_b84,
        tuning_b88,
        slot_count
    };
    u32 values[slot_count]{};
    u16 written{};
    u32 debug0{};
    bool reset_released{};
    bool read(u32 offset, u32 &value) const;
    bool write(u32 offset, u32 value);
    bool owns(u32 offset) const { return offset == 0x080 || index(offset) >= 0; }
private:
    static i32 index(u32 offset);
};
}
