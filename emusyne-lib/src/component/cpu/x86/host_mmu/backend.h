#pragma once
#include <cstddef>
#include "helpers/int.h"

namespace X86::host_mmu {
bool prepare_resident_layout(void *(*reserve)(size_t bytes));
struct mapping_backend {
    void *opaque{};
    bool (*backing)(void *, i32 fd, u64 offset, void *address, size_t bytes){};
    bool (*window)(void *, void *address, size_t bytes){};
    void *(*map)(void *, void *address, size_t bytes, i32 protection, i32 flags,
                 i32 fd, u64 offset){};
    i32 (*protect)(void *, void *address, size_t bytes, i32 protection){};
    i32 (*unmap)(void *, void *address, size_t bytes){};
    i32 (*commit)(void *, void *address, size_t bytes){};
};
bool install_mapping_backend(const mapping_backend &backend);
void remove_mapping_backend();
bool handle_resident_fault(u64 address, const u64 *gprs, u64 pc,
                           const u64 *simd_low, u64 *resume_pc, const u64 *host_flags = nullptr,
                           const void *host_fxsave = nullptr, u64 error = ~0ull);
#if defined(EMUSYNE_X64_PARA)
bool handle_resident_debug_trap(u64 pc, u64 *gprs, u64 *resume_pc);
bool handle_resident_divide_error(u64 pc, const u64 *gprs, const u64 *simd_low,
                                  const u64 *flags, const void *fxsave);
bool handle_resident_alignment_error(u64 pc, const u64 *gprs, const u64 *simd_low,
                                     const u64 *flags, const void *fxsave);
bool handle_resident_device_unavailable(u64 pc, const u64 *gprs, const u64 *simd_low,
                                        const u64 *flags, const void *fxsave);
// #MF (16) or #XM (19)
bool handle_resident_fp_error(u8 vector, u64 pc, const u64 *gprs, const u64 *simd_low,
                              const u64 *flags, const void *fxsave);
#endif
}
