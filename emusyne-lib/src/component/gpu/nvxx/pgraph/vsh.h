#pragma once
#include "helpers/int.h"
#include <array>

namespace NVxx::VSH {
// The XF's program memory: 136 instructions of four dwords (VP_UPLOAD_FROM_ID and
// VP_START_FROM_ID count in instructions).
constexpr u32 program_slots = 136;
using program_words = std::array<u32, program_slots * 4>;
// The instruction token is four dwords holding the 92-bit Kelvin XF encoding,
// shared by NV20 and NV2A.
struct core {
    std::array<std::array<f32, 4>, 16> v{}; // v0-v15 input attributes
    std::array<std::array<f32, 4>, 16> r{}; // r0-r11 temporaries; reading r12 gives oPos
    // Outputs: oPos 0, oD0 3, oD1 4, oFog 5, oPts 6, oB0 7, oB1 8, oT0-oT3 9-12. The output
    // address is four bits wide, so all 16 are writable.
    std::array<std::array<f32, 4>, 16> o{};
    std::array<f32, 4> a0{}; // address register (ARL)
    std::array<std::array<f32, 4>, 192> c{}; // c0-c191 constants
    u32 last_instruction{};
    bool wrote_constants{}; // since the caller cleared it: c no longer holds the draw's
    u32 run(const program_words &program, u32 start);
};
}
