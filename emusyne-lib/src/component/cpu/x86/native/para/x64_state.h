#pragma once
#include <cstddef>
#include <cstdint>
#include "helpers/int.h"

namespace X86::x64 {
struct alignas(16) state {
    uint32_t gpr[8]{};
    uint32_t flags{}, eip{};
    int64_t remaining{};
    void *cpu{};
    uint64_t reserved{};
    alignas(16) u8 fp[512]{}; // FXSAVE64: native x87/MMX/XMM image
};
struct alignas(16) integer_state {
    uint32_t gpr[8]{};
    uint32_t flags{}, eip{};
    int64_t remaining{};
    void *cpu{};
    void *public_entry{};
};
static_assert(sizeof(integer_state) == 64 && offsetof(integer_state, public_entry) == 56);
extern "C" void emusyne_x64_enter_integer(integer_state *, void *body);
constexpr uint32_t live_flags = 0xCD5; // OF/DF/SF/ZF/AF/PF/CF
static_assert(offsetof(state, flags) == 32 && offsetof(state, remaining) == 40);
static_assert(offsetof(state, cpu) == 48 && offsetof(state, fp) == 64);
static_assert(sizeof(state) == 576);
extern "C" void emusyne_x64_enter(state *, void *entry);
extern "C" void emusyne_x64_call_mir();
}
