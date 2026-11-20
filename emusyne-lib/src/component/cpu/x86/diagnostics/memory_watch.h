#pragma once

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#include <cstdio>
#include <optional>
#include <vector>
#include "helpers/int.h"

namespace X86 {

struct native_memory_watch_config {
    std::vector<u32> physical_bytes;
    u64 master_cycle_from{}, master_cycle_to{UINT64_MAX};
    bool stop_on_write{};

    std::optional<u32> load_eip;
    std::optional<u32> load_linear;
    u64 load_cpu_cycle_from{};
    FILE *output{};
};

struct staged_stack_watch_config {
    std::optional<u32> physical_byte;
    u64 cpu_cycle_from{}, cpu_cycle_to{UINT64_MAX};
    u32 record_limit{256};
    FILE *output{};
};

} // namespace X86
#endif
