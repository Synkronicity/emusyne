#pragma once
// What a resident host saves when the guest's code faults, one layout per host instruction set.
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace host_memory {
// x86 encoding order.
enum x86_64_gpr : size_t { rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15 };
struct alignas(16) x86_64_fault_context {
    // #DE has no architectural error code. Page-fault error words cannot use this value.
    static constexpr uint64_t divide_error = ~uint64_t{0};
    static constexpr uint64_t general_protection = ~uint64_t{1};
    static constexpr uint64_t debug_trap = ~uint64_t{2};
    static constexpr uint64_t timer_interrupt = ~uint64_t{3};
    static constexpr uint64_t wake_interrupt = ~uint64_t{4};
    // #MF (x87) and #XM (SIMD): no error code.
    static constexpr uint64_t x87_error = ~uint64_t{5};
    static constexpr uint64_t simd_error = ~uint64_t{6};
    static constexpr uint64_t device_not_available = ~uint64_t{7};
    static constexpr uint64_t fpu_guard = ~uint64_t{8};
    std::array<uint64_t, 16> gpr{};
    uint64_t pc{}, flags{}, error{}, address{};
    alignas(16) std::array<unsigned char, 512> fxsave{};
    std::array<unsigned char, 256> ymm_high{};
    // CR0's low byte at fxsave[464], which FXSAVE and FXRSTOR leave alone.
    void resume_ts(bool on) { fxsave[464] = on ? 8 : 0; }
    void use_c_floating_point() {
        const uint16_t cw = 0x037F; // FNINIT's
        const uint32_t mxcsr = 0x1F80;
        std::memcpy(fxsave.data(), &cw, sizeof cw);
        std::memset(fxsave.data() + 2, 0, 4); // FSW, and an empty stack's abridged tag word
        std::memcpy(fxsave.data() + 24, &mxcsr, sizeof mxcsr);
    }
};
static_assert(sizeof(x86_64_fault_context) == 928);
static_assert(offsetof(x86_64_fault_context, fxsave) == 160);

struct alignas(16) aarch64_fault_context {
    std::array<uint64_t, 31> gpr{};
    uint64_t sp{}, pc{}, pstate{}, fpcr{}, fpsr{};
    std::array<uint64_t, 32> simd_low{}, simd_high{};
};
static_assert(sizeof(aarch64_fault_context) == 800);
static_assert(offsetof(aarch64_fault_context, simd_high) == offsetof(aarch64_fault_context, simd_low) + 32 * 8);

// The context of the instruction set this is built for: what a fault in its own code saves.
#if defined(__x86_64__) || defined(_M_X64)
using host_fault_context = x86_64_fault_context;
#elif defined(__aarch64__) || defined(_M_ARM64)
using host_fault_context = aarch64_fault_context;
#endif
} // namespace host_memory
