#pragma once
#include "helpers/int.h"

namespace NVxx {
struct timer {
    u64 counter{}, observed{}, fraction{}, remaining{};
    u16 divisor{}, multiplier{};
    u32 pending{}, enable{}, alarm{};
    bool alarm_written{};
    bool running() const { return divisor && multiplier && multiplier <= divisor; }
    void advance(u64 now, u64 source_hz, u64 host_hz);
    u64 deadline(u64 source_hz, u64 host_hz) const;
    bool read(u32 offset, u32 &value) const;
    bool write(u32 offset, u32 value);
    void compare_again();
};
}
