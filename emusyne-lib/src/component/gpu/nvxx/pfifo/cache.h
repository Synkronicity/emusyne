#pragma once
#include "helpers/int.h"
#include <array>

namespace NVxx {
struct fifo_cache {
    u32 put{}, get{}, dma_put{}, dma_get{}, dma_state{};
    u32 hash0{}, hash1{};
    u32 channel_mode{}, channel_size{}, runout_put{}, runout_get{};
    u32 caches{}, dma_ctl{}, ref{}, dcount{}, execution{};
    // The pushbuffer DMA object: DMA_CTL carries its adjust, page-table and target bits under
    // VALID (bit 31), DMA_LIMIT its limit.
    static constexpr u32 dma_ctl_valid = 0x80000000u;
    u32 dma_limit{};
    u32 cache0_push{}, cache0_pull{}, cache0_hash{};
    u32 push0{}, push1{}, status{}, dma_push{}, dma_fetch{}, dma_instance{};
    u32 acquire0{}, acquire1{}, acquire2{}, semaphore{};
    u32 subroutine{}, pull0{}, pull1{}, engine{}, jmp_shadow{};
    // CACHE1 entries, method word with its subchannel and data, at 3800h/3804h + 8 per slot,
    // indexed by GET/PUT.
    std::array<u32, 256> cache_method{}, cache_data{};
    bool read(u32 offset, u32 &value) const;
    bool write(u32 offset, u32 value);
};
}