#pragma once
#include "helpers/int.h"
#include "pfifo_cache.h"

namespace NVxx {
struct fifo {
    fifo_cache cache;
    u32 ramht{}, ramfc{}, ramro{}, pending{}, enable{};
    u32 delay{}, dma_timeslice{}, timeslice{};
    u8 configured{};
    u32 unfinished{};
    u32 requested{};
    // A data word whose method cannot run yet: on hardware that word already sits in CACHE1.
    bool held{};
    static constexpr u32 interrupt_mask = 0x01111111;
    bool read(u32 offset, u8 width, u32 &value) const;
    bool write(u32 offset, u8 width, u32 value);
    bool irq() const { return (pending & enable) != 0; }
    u32 hash_base() const { return (ramht & 0x1f0) << 8; }
    u32 hash_bytes() const { return 4096u << ((ramht >> 16) & 3); }
    u32 hash_search() const { return 16u << ((ramht >> 24) & 3); }
    u32 context_base() const { return (ramfc & 0x1fc) << 8; }
    u32 runout_base() const { return (ramro & 0x1fe) << 8; }
    u32 runout_bytes() const { return ramro & 0x10000 ? 8192 : 512; }
};
}
