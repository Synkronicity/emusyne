#include "x86.h"
#include "emusyne_build_config.h"
#include "x86_internal.h"
#include "native/mir/cold_exit_sharing.h"
#include "native/native_jit.h"
#include "native/common/recovery_exception.h"

#if defined(__aarch64__)
#include "native/baseline/divider_a64.inc"
#endif

namespace X86 {

#if defined(EMUSYNE_X64_PARA)
extern "C" { volatile u8 x86_guest_ts; unsigned long long x86_nm_why[8], x86_nm_kind[16], x86_nm_op[512]; }
template<variants V>
bool native_recovery::divide_error(core<V> &cpu, u64 pc, const u64 *gprs,
                                   const u64 *simd_low, const u64 *flags,
                                   const void *fxsave) {
    if constexpr (cpu_traits<V>::isa686)
        return x86_native_jit<V>::reflect_divide_error(cpu, pc, gprs, simd_low, flags, fxsave);
    return false;
}

template<variants V>
bool native_recovery::alignment_error(core<V> &cpu, u64 pc, const u64 *gprs,
                                      const u64 *simd_low, const u64 *flags,
                                      const void *fxsave) {
    if constexpr (cpu_traits<V>::isa686)
        return x86_native_jit<V>::reflect_alignment_error(cpu, pc, gprs, simd_low, flags, fxsave);
    return false;
}

template<variants V>
bool native_recovery::device_unavailable(core<V> &cpu, u64 pc, const u64 *gprs,
                                         const u64 *simd_low, const u64 *flags,
                                         const void *fxsave) {
    if constexpr (cpu_traits<V>::isa686)
        return x86_native_jit<V>::reflect_device_unavailable(cpu, pc, gprs, simd_low, flags, fxsave);
    return false;
}

template<variants V>
bool native_recovery::fp_error(core<V> &cpu, u8 vector, u64 pc, const u64 *gprs,
                               const u64 *simd_low, const u64 *flags,
                               const void *fxsave) {
    if constexpr (cpu_traits<V>::isa686)
        return x86_native_jit<V>::reflect_fp_error(cpu, vector, pc, gprs, simd_low, flags, fxsave);
    return false;
}
#define X86_INSTANTIATE_DIVIDE(V) \
    template bool native_recovery::divide_error<V>(core<V> &,u64,const u64 *,const u64 *,const u64 *,const void *); \
    template bool native_recovery::alignment_error<V>(core<V> &,u64,const u64 *,const u64 *,const u64 *,const void *); \
    template bool native_recovery::device_unavailable<V>(core<V> &,u64,const u64 *,const u64 *,const u64 *,const void *); \
    template bool native_recovery::fp_error<V>(core<V> &,u8,u64,const u64 *,const u64 *,const u64 *,const void *);
#if EMUSYNE_HAS_X86(v8086)
X86_INSTANTIATE_DIVIDE(v8086)
#endif
#if EMUSYNE_HAS_X86(v80286)
X86_INSTANTIATE_DIVIDE(v80286)
#endif
#if EMUSYNE_HAS_X86(v80386)
X86_INSTANTIATE_DIVIDE(v80386)
#endif
#if EMUSYNE_HAS_X86(v80486)
X86_INSTANTIATE_DIVIDE(v80486)
#endif
#if EMUSYNE_HAS_X86(v80586)
X86_INSTANTIATE_DIVIDE(v80586)
#endif
#if EMUSYNE_HAS_X86(v80686_p2)
X86_INSTANTIATE_DIVIDE(v80686_p2)
#endif
#if EMUSYNE_HAS_X86(v80686_p3)
X86_INSTANTIATE_DIVIDE(v80686_p3)
#endif
#undef X86_INSTANTIATE_DIVIDE
#endif

#if EMUSYNE_HAS_X86(v8086)
template struct core<v8086>;
#endif
#if EMUSYNE_HAS_X86(v80286)
template struct core<v80286>;
#endif
#if EMUSYNE_HAS_X86(v80386)
template struct core<v80386>;
#endif
#if EMUSYNE_HAS_X86(v80486)
template struct core<v80486>;
#endif

} // namespace X86
