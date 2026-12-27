#pragma once

#include <array>
#include "helpers/int.h"

struct host_shown_display {
    static constexpr u32 sixths_one = 6;
    u32 slot{};
    u64 sequence{}, generation{};
    void *texture{};
    i32 memory_fd{-1};
    u64 memory_size{};
    u32 memory_type{};
    std::array<u8, 32> device_uuid{};
    u32 width{}, height{};
    u32 sixths{sixths_one};
    u32 usage{};
    u64 flips{}; // the game's flips up to the one this picture is of (0: not counted)
};
