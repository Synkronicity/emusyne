#pragma once

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "helpers/int.h"

namespace X86 {
struct state_trace_config {
    struct interval {
        u64 first{}, end{};
        bool valid() const { return first <= end; }
        bool contains(u64 value) const { return first <= value && value < end; }
    };
    std::string block_path, fault_path, interrupt_path;
    interval blocks;
    std::optional<interval> cycles;
    u64 checkpoint_period{1u << 22};
    std::vector<std::pair<u32, u32>> physical_ranges;
    bool hash_memory{};

    bool valid() const {
        if (!blocks.valid() || (cycles && !cycles->valid()) || !checkpoint_period) return false;
        for (const auto &[address, length] : physical_ranges)
            if (!length || u64(address) + length > (u64(1) << 32)) return false;
        return true;
    }
};
}
#endif
