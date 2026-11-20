#pragma once

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#include <optional>
#include "helpers/int.h"

namespace X86 {

struct ci_watch_config {
    std::optional<u32> physical_byte;
    std::optional<u32> eax;
    std::optional<u32> instruction_eip;
    std::optional<u32> linear;
    u64 cpu_cycle_from{};
    u64 master_cycle_from{};
    u32 physical_record_limit{64};
};

} // namespace X86
#endif
