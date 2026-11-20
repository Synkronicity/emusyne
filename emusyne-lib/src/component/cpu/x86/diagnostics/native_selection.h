#pragma once

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#include <optional>
#include <string>
#include "helpers/int.h"

namespace X86 {
struct native_diagnostic_config {
    struct replay_options {
        bool enabled{}, once{}, x87{}, linked{}, architectural_only{}, comparisons_only{};
        u32 eip{};
        u32 eip_end{};
        [[nodiscard]] bool selects(u32 at) const { return !eip || (eip_end ? at >= eip && at < eip_end : at == eip); }
        u32 instruction_limit{};
        u64 after_cycle{};
    } replay;
    struct compile_schedule_options {
        std::string record_path, replay_path;
        bool frame_gated{};
        bool empty() const { return record_path.empty() && replay_path.empty(); }
        bool valid() const {
            return (record_path.empty() || (replay_path.empty() && !frame_gated)) &&
                   (replay_path.empty() || frame_gated);
        }
    } compile_schedule;
    bool para_check{};
    u64 para_check_after{};
    u64 family_mask{~0ull};
    u32 compile_limit{};
    bool report_attempt_frames{};
    bool verify_mask{};
    bool verify_fault_pins{};
    bool checked_writes{};
    bool slow_rep_blocks{};
    u32 cfg_path_eip{};
    std::optional<u32> deny_linear;
    std::optional<u32> deny_physical;
    std::optional<u64> deny_hash;

    bool valid() const { return (!deny_hash || deny_physical.has_value()) && compile_schedule.valid(); }
    bool denies(u32 linear, u32 physical, u64 hash) const {
        return (deny_linear && *deny_linear == linear) ||
               (deny_physical && *deny_physical == physical && (!deny_hash || *deny_hash == hash));
    }
};
}
#endif
