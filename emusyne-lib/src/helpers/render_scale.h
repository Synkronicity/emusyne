#pragma once
#include <algorithm>
#include <cstdlib>
#include "helpers/int.h"

namespace scales {

inline constexpr u32 one = 6, most = 16 * one;

constexpr u32 scaled(u32 samples, u32 sixths) { return (samples * sixths + one / 2) / one; }

inline u32 sixths_of(const char *text) {
    if (!text || !*text) return 0;
    char *end = nullptr;
    f64 value = std::strtod(text, &end);
    if (end && *end == '/') {
        const f64 below = std::strtod(end + 1, &end);
        value = below > 0.0 ? value / below : 0.0;
    }
    if (!(value > 0.0)) return 0;
    return std::clamp<u32>(static_cast<u32>(value * one + 0.5), one, most);
}

} // namespace scales
