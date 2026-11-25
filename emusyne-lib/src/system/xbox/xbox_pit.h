#pragma once
#include <array>
#include "helpers/int.h"
#include "component/misc/pit8254/pit8254.h"

namespace XBOX {
struct core;

struct PIT {
    explicit PIT(core *parent) : bus(parent) {}
    u64 deadline() const;
    void schedule();
    void advance(u64 now);
    bool read(u16 port, u8 width, u32 &value);
    bool write(u16 port, u8 width, u8 value);
    void reset();

    static constexpr u64 hz = 1'125'000;
    // Its clocks in as many board ticks.
    static constexpr u64 clocks_per = 9, ticks_per = 8'000;
    core *bus;
    PIT8254::core chip;
    std::array<u64, 3> observed{};
};
}
