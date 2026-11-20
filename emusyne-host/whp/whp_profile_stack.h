#pragma once
#include <array>
#include <cstdint>
namespace whp {
struct profile_stack {
    std::array<uint64_t, 64> pcs{};
    unsigned count{};
    const char *stop{"empty"};
};
profile_stack capture_profile_stack(const std::array<uint64_t, 17> &, unsigned limit = 64);
}
