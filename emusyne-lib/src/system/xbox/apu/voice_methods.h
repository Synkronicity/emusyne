#pragma once
#include "helpers/int.h"
#include "voice_render.h"
#include <bitset>
#include <array>

namespace XBOX::APU::VOICE {
// Voice records live in VPV guest RAM.
struct core {
    static constexpr u32 count = 256, record_size = 128;
    u16 selected{};
    u32 antecedent{};
    struct list { u16 top{}, current{}, next{}; };
    std::array<list, 3> lists{}; // 2D, 3D, multipass
    u64 activations{}, rendered_frames{};
    std::bitset<count> locked;
    std::array<voice_state, count> states{};
    u64 writes{};
    static bool accepts(u32 method, u32 value);
    static bool needs_memory(u32 method) { return method != 0x120 && method != 0x2f8 && method != 0x2fc; }
    bool start(u32 value, u32 table, void *context,
               bool (*read)(void *, u64, u32 &), bool (*write)(void *, u64, u32));
    bool command(u32 method, u32 value, u32 table, void *context,
                 bool (*read)(void *, u64, u32 &), bool (*write)(void *, u64, u32));
};
}
