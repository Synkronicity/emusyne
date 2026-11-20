#pragma once
#include "helpers/int.h"
#include <array>

namespace NVxx {
// CTX_SWITCH1-5 (14Ch-15Ch) hold the object the current method runs on: PGRAPH loads them from
// the subchannel's CTX_CACHE entry as each method arrives, so an interrupt handler finds the
// object that trapped: its class, notifier and user instance.
struct graphics_context {
    u32 control{}, user{};
    std::array<u32, 5> object{};
    bool read(u32 offset, u32 &value) const;
    bool write(u32 offset, u32 value);
};
}