#pragma once
#include "../../x86.h"

#if defined(EMUSYNE_X64_PARA)
namespace X86::native_recovery {
inline bool divide_error_ready{};
inline bool alignment_error_ready{};
template<variants V>
bool divide_error(core<V> &cpu, u64 pc, const u64 *gprs, const u64 *simd_low,
                  const u64 *flags, const void *fxsave);
template<variants V>
bool alignment_error(core<V> &cpu, u64 pc, const u64 *gprs, const u64 *simd_low,
                     const u64 *flags, const void *fxsave);
template<variants V>
bool device_unavailable(core<V> &cpu, u64 pc, const u64 *gprs, const u64 *simd_low,
                        const u64 *flags, const void *fxsave);
// #MF 16 / #XM 19 at x87/SSE/MMX instruction or FWAIT
template<variants V>
bool fp_error(core<V> &cpu, u8 vector, u64 pc, const u64 *gprs, const u64 *simd_low,
              const u64 *flags, const void *fxsave);
}
#endif
