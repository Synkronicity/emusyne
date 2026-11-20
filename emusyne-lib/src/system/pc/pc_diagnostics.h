#pragma once

#include "pc_audio_config.h"

#if (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG) || \
    (defined(PC_EVENT_PROFILE) && PC_EVENT_PROFILE) || \
    (defined(PC_AUDIO_STATE_PROFILE) && PC_AUDIO_STATE_PROFILE) || \
    (defined(PC_NONRAM_CENSUS) && PC_NONRAM_CENSUS) || \
    (defined(PC_SCHEDULER_DIAG) && PC_SCHEDULER_DIAG)
#define PC_BOARD_DIAGNOSTICS 1
#include <array>
#include <optional>
#include <string>
#include "helpers/int.h"

namespace PC {
struct diagnostic_config {
    using frame_ranges = std::array<u64, 4>;
#if defined(PC_EVENT_PROFILE) && PC_EVENT_PROFILE
    std::optional<frame_ranges> events;
#endif
#if defined(PC_AUDIO_STATE_PROFILE) && PC_AUDIO_STATE_PROFILE
    std::optional<frame_ranges> audio;
    std::string audio_transactions;
    bool irq_latency{};
#if PC_AUDIO_PER_SAMPLE
    bool audio_shadow{};
#endif
#endif
#if defined(PC_NONRAM_CENSUS) && PC_NONRAM_CENSUS
    std::optional<frame_ranges> nonram;
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    bool guest_console{};
    std::string frame_gate_path;
    bool frame_gate_ram_hash{};
#endif
#if defined(PC_SCHEDULER_DIAG) && PC_SCHEDULER_DIAG
    bool scheduler_deadlines{};
#endif
    static bool valid_ranges(const frame_ranges &ends) {
        return ends[0] && ends[0] < ends[1] && ends[1] < ends[2] && ends[2] < ends[3];
    }
};
}
#endif
