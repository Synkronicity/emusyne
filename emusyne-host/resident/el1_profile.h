#pragma once

#include <cstdint>
#include <string>

namespace el1 {
enum class profile_state { idle, armed, recording, stopping, saving, complete, failed };
struct profile_status {
    profile_state state{profile_state::idle};
    std::string path, error;
    uint64_t samples{}, first_frame{}, last_frame{}, elapsed_ns{};
    uint32_t hz{1000}, max_seconds{120};
};

bool start_profile(const std::string &absolute_csv_path, uint32_t hz = 1000,
                   uint32_t max_seconds = 120);
void stop_profile();
profile_status get_profile_status();
void poll_profile();
} // namespace el1
