#pragma once
#include <atomic>
#include <cstdint>
namespace X86::x64 {
using compile_filter_t = bool (*)(uint32_t guest_pc, u32 opcode, u32 modrm);
inline std::atomic<compile_filter_t> compile_filter{};
}
