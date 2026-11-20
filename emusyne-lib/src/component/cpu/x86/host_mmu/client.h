#pragma once
#include "component/cpu/x86/x86.h"
#if defined(EMUSYNE_X64_PARA)
#include "component/cpu/x86/native/common/recovery_exception.h"
#endif

namespace X86::host_mmu {
struct client {
    static constexpr u64 permission_view_mask = 3ull << 48;
    void *cpu{};
    void *board{};
    u32 ram_bytes{}, lfb_base{}, lfb_bytes{};
    bool legacy_hole{};
    bool host_dispatch{};
    void (*context)(void *, u32 token, u64 key, u8 *dispatch, u8 *slow){};
    void (*windows)(void *, u8 *, u8 *, u32 *, u8 *, u32 *, u8 *, u64){};
    void (*board_windows)(void *, u8 *, u8 *, u32 *){};
    bool (*ci_site)(void *, u64 pc, const u64 *gprs){};
    void *(*fallback)(void *, u8){};
    bool (*translation_live)(void *, u32, u32){};
    bool (*fetch_table)(void *, u32, u32 &){};
    bool (*snapshot)(void *, u64 &, u32 *){};
    bool (*is_code)(void *, u32){};
    void (*fetch_table_written)(void *){};
    u64 (*ticks)(void *){};
    u32 (*eip)(void *){};
    u16 (*cs)(void *){};
    bool (*fault)(void *, u32, bool, const u64 *, u64, const u64 *, u64 *, bool,
                  const u64 *, const void *){};
    void (*attach_lfb)(void *, u8 *){};
    u32 (*projection)(void *, bool){};
    bool (*native)(void *){};
#if defined(EMUSYNE_X64_PARA)
    bool (*alignment_error)(void *, u64, const u64 *, const u64 *, const u64 *, const void *){};
    bool (*divide_error)(void *, u64, const u64 *, const u64 *, const u64 *, const void *){};
    bool (*device_unavailable)(void *, u64, const u64 *, const u64 *, const u64 *, const void *){};
    bool (*fp_error)(void *, u8, u64, const u64 *, const u64 *, const u64 *, const void *){};
    bool (*debug_trap)(void *, u64, u64 *, u64 *){};
#endif
    bool (*lfb_available)(void *){};
};
template<class C, class F> decltype(auto) visit_client_cpu(C &cpu, F fn) {
    if constexpr (requires { cpu.visit(fn); }) return cpu.visit(fn);
    else return fn(cpu);
}

template<class C> client bind_cpu(C &cpu) {
    client out{};
    out.cpu = &cpu;
    out.host_dispatch = visit_client_cpu(cpu, [](auto &c) {
        return std::remove_reference_t<decltype(c)>::host_dispatch;
    });
    out.context = [](void *p, u32 token, u64 key, u8 *dispatch, u8 *slow) {
        visit_client_cpu(*static_cast<C *>(p), [&](auto &c) {
            using core_type = std::remove_reference_t<decltype(c)>;
            c.host_mmu_set_context_token(token, key);
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
            if constexpr (core_type::host_dispatch) c.host_mmu_set_dispatch_aperture(dispatch);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            if constexpr (core_type::hot_slow) c.host_mmu_set_dispatch_slow_aperture(slow);
#endif
#endif
        });
    };
    out.windows = [](void *p, u8 *read, u8 *write, u32 *physical,
                     u8 *flags, u32 *pte, u8 *permissions, u64 view_span) {
        visit_client_cpu(*static_cast<C *>(p), [&](auto &c) {
            c.host_mmu_set_windows(read, write, view_span);
            c.host_mmu_physical_page = physical;
            c.host_mmu_mapping_flags = flags;
            c.host_mmu_pte_address = pte;
            c.host_mmu_permissions = permissions;
            c.invalidate_stack_cache();
        });
    };
    out.fallback = [](void *p, u8 bank) -> void * {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) -> void * {
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
            if constexpr (std::remove_reference_t<decltype(c)>::host_dispatch)
                return c.native_host_dispatch_fallback;
#endif
            return nullptr;
        });
    };
    out.translation_live = [](void *p, u32 linear, u32 table) {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) { return c.host_mmu_translation_live(linear, table); });
    };
    out.fetch_table = [](void *p, u32 linear, u32 &table) {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) { return c.host_mmu_fetch_table(linear, table); });
    };
    out.snapshot = [](void *p, u64 &key, u32 *directory) {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) { return c.host_mmu_context_snapshot(key, directory); });
    };
    out.is_code = [](void *p, u32 physical) {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) { return c.host_mmu_physical_is_code(physical); });
    };
    out.fetch_table_written = [](void *p) {
        visit_client_cpu(*static_cast<C *>(p), [](auto &c) { c.fetch_a_page_table_was_written(); });
    };
    out.ticks = [](void *p) { return visit_client_cpu(*static_cast<C *>(p), [](auto &c) { return c.cpu_clock(); }); };
    out.eip = [](void *p) { return visit_client_cpu(*static_cast<C *>(p), [](auto &c) { return c.regs.EIP; }); };
    out.cs = [](void *p) { return visit_client_cpu(*static_cast<C *>(p), [](auto &c) { return c.regs.CS; }); };
    out.projection = [](void *p, bool write) {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) { return c.host_mmu_projection(write); });
    };
    out.ci_site = [](void *p, u64 pc, const u64 *gprs) {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) { return c.host_mmu_fault_is_ci_site(pc, gprs); });
    };
    out.native = [](void *p) {
        return visit_client_cpu(*static_cast<C *>(p), [](auto &c) { return c.host_mmu_fault_is_native(); });
    };
#if defined(EMUSYNE_X64_PARA)
    out.alignment_error = [](void *p, u64 pc, const u64 *gprs, const u64 *simd,
                             const u64 *flags, const void *fxsave) {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) {
            return X86::native_recovery::alignment_error(c, pc, gprs, simd, flags, fxsave);
        });
    };
    out.divide_error = [](void *p, u64 pc, const u64 *gprs, const u64 *simd,
                          const u64 *flags, const void *fxsave) {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) {
            return X86::native_recovery::divide_error(c, pc, gprs, simd, flags, fxsave);
        });
    };
    out.device_unavailable = [](void *p, u64 pc, const u64 *gprs, const u64 *simd,
                                const u64 *flags, const void *fxsave) {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) {
            return X86::native_recovery::device_unavailable(c, pc, gprs, simd, flags, fxsave);
        });
    };
    out.fp_error = [](void *p, u8 vector, u64 pc, const u64 *gprs, const u64 *simd,
                      const u64 *flags, const void *fxsave) {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) {
            return X86::native_recovery::fp_error(c, vector, pc, gprs, simd, flags, fxsave);
        });
    };
    out.debug_trap = [](void *p, u64 pc, u64 *gprs, u64 *resume_pc) {
        return visit_client_cpu(*static_cast<C *>(p), [&](auto &c) {
            return c.host_mmu_source_exit_trap(pc, gprs, resume_pc);
        });
    };
#endif
    return out;
}
}
