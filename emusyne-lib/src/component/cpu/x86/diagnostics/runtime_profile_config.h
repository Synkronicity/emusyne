#pragma once

#if defined(PC_CI_RUNTIME_PROFILES)
#include <optional>
#include <string>
#include "helpers/int.h"
namespace X86 {
struct runtime_profile_config {
    enum class scope { off, whole_run, segmented };
    scope interpreter{scope::off};
    scope block_validation{scope::off};
    bool transitions{}, report_frames{}, frame_coverage{};
    bool block_hotness{}, translations{}, flags{}, x87{}, division{};
    bool native_staging{}, native_flags{};
    bool native_stats{}, native_admission{};
    bool native_compile_report{}, native_compile_time{}, native_compile_stages{};
    std::optional<u64> frame_split;
    std::string native_map_path;
    bool native_map_code{true};
    std::string aperture_path;
    std::string slow_path;
};
}
#endif
