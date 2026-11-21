#pragma once
#include "helpers/int.h"
#include <array>

namespace NVxx {
struct crtc_registers {
    u8 index{}, fifo_control{}, fifo_low_water{}, tv_latency{};
    std::array<u8, 256> extended{};
    bool unlocked{}, fifo_control_written{}, fifo_low_water_written{};
    bool read(u32 offset, u8 width, u32 &value) const;
    bool write(u32 offset, u8 width, u32 value);
    bool read_index(u8 selected, u8 &value) const;
    bool write_index(u8 selected, u8 value);
};
}
