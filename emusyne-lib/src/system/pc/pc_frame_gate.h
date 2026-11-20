#pragma once

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#include <cstdio>
#include <csignal>
#include <string>
#include "helpers/int.h"

namespace PC {
class frame_gate {
    FILE *ready{};
    bool hash_ram{};
#ifndef _WIN32
    std::sig_atomic_t consumed{};
    struct sigaction previous_action{};
#endif
    void close();
public:
    frame_gate() = default;
    frame_gate(const frame_gate &) = delete;
    frame_gate &operator=(const frame_gate &) = delete;
    ~frame_gate();
    void configure(const std::string &path, bool ram_hash);
    bool hash_ram_requested() const { return ready && hash_ram; }
    void wait(u64 frame, u64 master_cycles);
};
}
#endif

