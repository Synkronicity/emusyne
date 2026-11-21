#pragma once
#include "helpers/int.h"
#include "component/misc/mc146818/mc146818.h"

namespace XBOX {
struct core;

struct RTC {
    explicit RTC(core *parent) : bus(parent) {}
    u64 deadline() const;
    void schedule();
    void advance(u64 now);
    bool read(u16 port, u8 width, u32 &value);
    bool write(u16 port, u8 width, u8 value);
    void reset();
    [[nodiscard]] i64 utc() const;
    void set_utc(i64 seconds);

    core *bus;
    MC146818::core chip;
    struct { u64 epoch{}, observed{}, update_due{32768}; bool nmi_disabled{}; } clock;
};
}
