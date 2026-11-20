#pragma once

#if defined(PC_CI_NATIVE_EAGER_INVALIDATION) || \
    defined(PC_CI_NATIVE_EAGER_EXACT_SPAN) || \
    defined(PC_CI_NATIVE_EAGER_QUARANTINE) || \
    defined(PC_CI_NATIVE_HOST_DISPATCH_COMPANION) || \
    defined(PC_CI_NATIVE_HOST_DISPATCH_TWO_PLANE) || \
    defined(PC_CI_NATIVE_HOST_DISPATCH_ONE_PLANE) || \
    defined(PC_CI_HOST_DISPATCH_CI_OWNER_LINK) || \
    defined(PC_CI_NATIVE_INLINE_BOUNDARY)
#error "Retired x86 dispatch/invalidation experiment; use the standard backend policy"
#endif

// A load of a word just stored through another virtual address of its page takes about 70 cycles
// more on the A78C and 3.4 ns more on the M4.
#if defined(__aarch64__)
#define PC_CI_ONE_WINDOW 1
#endif

#if defined(EMUSYNE_X64_PARA)
#define PC_CI_SUPERVISOR_WINDOWS 1
extern "C" volatile u8 x86_guest_ts;
extern "C" unsigned long long x86_nm_why[8], x86_nm_kind[16], x86_nm_op[512]; // TEMP
namespace X86 {
inline bool host_fp_errors{};
}
#if !defined(PC_PARA_VIEWS_OFF)
#define PC_PARA_VIEWS 1
#define PC_CI_ONE_WINDOW 1
namespace X86 {
inline constexpr u32 host_mmu_para_view_first = 0, host_mmu_para_views = 3;
inline constexpr unsigned long long host_mmu_para_guard = 40ull << 30;
inline constexpr unsigned long long host_mmu_para_view_offset(unsigned long long span, u32 v) {
    return host_mmu_para_view_first * span + host_mmu_para_guard + v * ((1ull << 32) + host_mmu_para_guard);
}

inline constexpr unsigned long long host_mmu_pool_bytes(unsigned long long span) {
    return host_mmu_para_view_offset(span, host_mmu_para_views);
}

inline bool host_fs_base{};
// The host's shared user and hypervisor pages: 0x7FFE0000, 0x7FFE8000.
// The Xbox: one address space, ring 0.
inline bool host_zero_base_available{}, host_zero_base{};
}
#endif
#else
namespace X86 {
inline constexpr bool host_fp_errors = false;
}
#endif

#if defined(__aarch64__)
#if defined(PC_CI_NATIVE_HOST_DISPATCH) && PC_CI_NATIVE_HOST_DISPATCH != 1
#error "AArch64 x86 requires host-aperture dispatch"
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW) && \
    PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW != 1
#error "AArch64 x86 requires HOT/SLOW aperture dispatch"
#endif
#ifndef PC_CI_NATIVE_HOST_DISPATCH
#define PC_CI_NATIVE_HOST_DISPATCH 1
#endif
#ifndef PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW
#define PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW 1
#endif
#endif

#if defined(__aarch64__)
#if defined(PC_CI_NATIVE_GPR_PIN) && PC_CI_NATIVE_GPR_PIN != 1
#error "AArch64 x86 requires the resident GPR bank"
#endif
#if defined(PC_CI_NATIVE_GPR_PIN_CALLER) && PC_CI_NATIVE_GPR_PIN_CALLER != 1
#error "AArch64 x86 requires the caller/callee resident GPR ABI"
#endif
#if defined(PC_CI_NATIVE_GPR_PIN_CALLER_COUNT) && \
    PC_CI_NATIVE_GPR_PIN_CALLER_COUNT != 4 && \
    PC_CI_NATIVE_GPR_PIN_CALLER_COUNT != 7 && \
    PC_CI_NATIVE_GPR_PIN_CALLER_COUNT != 8
#error "AArch64 x86 supports 4/4, 7/1, or 8/0 caller/callee resident GPR splits"
#endif
#define PC_CI_NATIVE_GPR_PIN 1
#define PC_CI_NATIVE_GPR_PIN_CALLER 1
#ifndef PC_CI_NATIVE_GPR_PIN_CALLER_COUNT
#define PC_CI_NATIVE_GPR_PIN_CALLER_COUNT 7
#endif
#endif

