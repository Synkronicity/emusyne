#pragma once

#include <optional>
#include <string>
#include "helpers/int.h"
#include "diagnostics/boundary_trace.h"
#include "diagnostics/state_trace.h"
#include "diagnostics/native_selection.h"
#include "diagnostics/runtime_profile_config.h"

namespace X86 {
struct native_catalog_config {
    std::string path;
    u32 limit{65536};
    u32 workers{1};
};
struct execution_config {
    bool native{};
    bool asynchronous{true};
    u32 hot_threshold{256};
    bool tiered_compilation{};
    bool mir_upgrades{true};
    u32 baseline_threshold{2};
    bool shared_cfg{true};
    native_catalog_config catalog;
    bool kernel_hot_view{};
    // A zero-based 32-bit CS whose limit is not 4G: the Xbox's 0xBFFFFFFF CS.
    bool cs_limit_pin{};
    bool para{};
    bool para_segmented{};
    std::optional<u32> instruction_limit;
    std::optional<u32> duration_divisor;
    bool cached_chain{true};
    bool physical_blocks{true};
#if defined(PC_CI_RUNTIME_PROFILES)
    runtime_profile_config profiles;
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    boundary_diagnostic_config boundary_diagnostics;
    state_trace_config state_trace;
    native_diagnostic_config native_diagnostics;
#endif
};
}
