#pragma once

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#include <optional>
#include "helpers/int.h"

namespace X86 {
struct boundary_diagnostic_config {
    struct interval {
        u64 first{}, last{};
        bool contains(u64 cycle) const { return cycle >= first && cycle <= last; }
    };
    struct memory_range {
        u32 address{}, dwords{};
        bool valid() const {
            return dwords && dwords <= 4096 &&
                   u64(address) + u64(dwords) * 4 <= (u64(1) << 32);
        }
    };
    struct linear_dump : memory_range {
        std::optional<u32> eip;
    };
    std::optional<interval> trace;
    bool registers{};
    std::optional<linear_dump> linear_memory;
    std::optional<memory_range> physical_hash;
    std::optional<u32> physical_word;
    u64 physical_word_period{1};
#if defined(PC_AUDIO_STATE_PROFILE) && PC_AUDIO_STATE_PROFILE
    std::optional<u32> deadline_eip;
#endif
    bool force_every_boundary{};
    std::optional<interval> force_window;

    bool force(u64 cycle) const {
        return force_every_boundary || (force_window && force_window->contains(cycle));
    }

    bool valid() const {
        return (!trace || trace->first <= trace->last) &&
               (!force_window || force_window->first <= force_window->last) &&
               (!linear_memory || linear_memory->valid()) &&
               (!physical_hash || physical_hash->valid()) && physical_word_period;
    }
};
}
#endif
