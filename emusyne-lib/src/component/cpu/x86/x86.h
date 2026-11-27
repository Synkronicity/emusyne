#pragma once
#include <csetjmp>
#include <cassert>
#include <algorithm>

#include <atomic>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#if defined(PC_CODE_WRITE_CENSUS)
#include "helpers/test_env.h"
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#include "helpers/console_diagnostics.h"
#include "helpers/diagnostic_fd.h"
#include <bitset>
#include <deque>
#include "diagnostics/ci_watch.h"
#include "diagnostics/memory_watch.h"
#include "diagnostics/cfg_compile.h"
#endif
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "helpers/int.h"
#include "x86_backend_policy.h"
#include "execution_config.h"
#include "registers.h"
#include "ci/fault_map.h"
#include "host_fault_access.h"
#if defined(PC_MEMORY_TIMING)
#include "diagnostics/memory_observer.h"
#define X86_CI_CELL_TARGET(cpu, cell) ci_cell_target(cpu, cell)
#else
#define X86_CI_CELL_TARGET(cpu, cell) ((cell)->exec)
#endif
#include "native/common/recovery_unwind.h"
#include "mmu_watch.h"
#if defined(PC_CI_RUNTIME_PROFILES) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#include "x86_aperture_profile.h"
#endif
#if defined(PC_CI_RUNTIME_PROFILES) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#define X86_SLOW_PROFILE 1
#include "x86_slow_profile.h"
#endif
#include "x86_traits.h"
#include "x86_mtrr.h"
#include "x86_pat.h"
#include "x86_apic_base.h"
#include "x86_p6_poweron.h"
#include "x86_p6_l2.h"
#include "x86_region.h"
#include "x86_dispatch_sources.h"
#include "x86_code_hash.h"
#include "x87.h"


#define X86_UNEMULATED(...)                                            \
    do {                                                               \
        static bool joc_unemulated_warned = false;                     \
        if (!joc_unemulated_warned) {                                  \
            joc_unemulated_warned = true;                              \
            fprintf(stderr, "[X86-UNEMULATED] " __VA_ARGS__);          \
            fputc('\n', stderr);                                       \
        }                                                              \
    } while (0)

#include "x86_host_abi.h"
#include "x86_bus.h"

namespace X86 {
struct cached_mov_leaf_observer_state {
    u64 cells[4][2][2][4][2]{};
    u64 base_only[2][2]{};
    u64 lea_memory_cells[2][2][2]{};
};

enum flag_profile_bits : u8 {
    FP_CF = 1 << 0,
    FP_PF = 1 << 1,
    FP_AF = 1 << 2,
    FP_ZF = 1 << 3,
    FP_SF = 1 << 4,
    FP_OF = 1 << 5,
    FP_ALL = FP_CF | FP_PF | FP_AF | FP_ZF | FP_SF | FP_OF,
};

#include "diagnostics/runtime_profile_state.inc"

struct tlb_entry {
    u32 tag{};
    u32 physical_page{};
    u32 pte_address{};
    u32 user_tag{};
    u8 *host_page{};
    u8 permissions{};
};
static_assert(sizeof(tlb_entry) == 32);

template<variants V>
struct x86_native_jit;
template<variants V> struct x86_region_test_access;
template<variants V> struct x86_limited_cs_test_access;

struct ad_write { u32 addr; u8 val; u32 eip; u64 cyc; };

struct irq_event { u64 cyc; u8 vec; bool nmi; };

struct io_event { u16 port; u8 size; bool write; u32 value; };

struct el1_read_walk_result {
    u32 physical_page{};
    u32 fault_error{}; // x86 #PF P|W|U bits
    bool mapped{};
};

struct host_mmu_page_state {
    u32 physical_page{};
    u32 directory_page{};
    u32 table_page{};
    u32 pte_address{};
    u8 permissions{};
    bool read_ready{};
    bool write_ready{};
    bool user_read_ready{};
    bool user_write_ready{};
    bool supervisor_read_ready{};
};

template<variants V>
struct alignas(4096) core {
    using traits = cpu_traits<V>;
    static constexpr variants variant = V;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    static constexpr bool host_dispatch = traits::native_tier;
#else
    static constexpr bool host_dispatch = false;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    static constexpr bool hot_slow = traits::native_tier;
#else
    static constexpr bool hot_slow = false;
#endif
    core();
    explicit core(const execution_config &options);
    void configure_execution(const execution_config &options);
    execution_config execution_configuration() const { return execution_options; }
#if defined(PC_CI_RUNTIME_PROFILES)
private:
    void configure_runtime_profiles(const runtime_profile_config &options);
public:
#endif
    ~core();

    void reset();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    void configure_ci_watch(const ci_watch_config &options);
    void configure_native_memory_watch(const native_memory_watch_config &options);
    void configure_staged_stack_watch(const staged_stack_watch_config &options);
    void configure_compile_diagnostics(const cfg_diagnostic::config &options);
#endif
    void request_reset() {
        guest_reset_pending = true;
        d.rep_budget_end = true;
        virtual_end() = true;
    }

    [[nodiscard]] bool reset_requested() const { return guest_reset_pending; }
    bool service_requested_reset() {
        if (!guest_reset_pending) return false;
        reset();
        return true;
    }
    u32 step();
    u32 step_unchecked();
    u32 step_unchecked_no_interrupt();
    u32 debugger_step_unchecked(u64 *scheduler_cycles = nullptr);
    void run(u64 *master_cycles, const i64 *next_event,
                                  u64 fallback_deadline);
    bool service_pending_interrupt();
    u32 run_virtual_block(u64 *master_cycles, const i64 *next_event,
                                               u64 fallback_deadline, u32 max_instructions);
    [[nodiscard]] u32 virtual_block_instruction_limit() const {
        return cached_decode_instruction_limit;
    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    void trace_frame_boundary(u64 frame, u64 master_cycles, u64 ram_hash,
                              bool have_ram_hash);
#endif
    u32 finish_fault_step();
    [[nodiscard]] u32 settle_virtual_block_escape(u32 current_cycles,
                                                  bool include_current);
    [[nodiscard]] u32 interrupted_step_cycles() {
        return take_standalone_bus_wait(instruction_ticks(d.cyc));
    }

    fault_jmp_context &fault_context() { return fault_jmp; }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    fault_jmp_context &active_fault_context();
#else
    [[gnu::always_inline]] fault_jmp_context &active_fault_context() { return fault_jmp; }
#endif
    template<class Test> auto test_host_mmu_chain(Test &&test) {
        const bool active = cached_chain_active, raw = cached_chain_host_mmu;
        auto result = test(cached_chain_active, cached_chain_host_mmu);
        cached_chain_active = active;
        cached_chain_host_mmu = raw;
        return result;
    }

    [[nodiscard]] bool host_mmu_supervisor_windows() const {
#if defined(PC_CI_SUPERVISOR_WINDOWS)
        return host_mmu_projection_span != 0;
#else
        return false;
#endif
    }

    [[nodiscard]] bool host_mmu_cpl_admitted() const {
#if defined(PC_CI_SUPERVISOR_WINDOWS)
        return cpl() == 3 || host_mmu_supervisor_windows();
#else
        return cpl() == 3 || cpl() == 0;
#endif
    }

    [[nodiscard]] u32 host_mmu_projection(bool write) const {
        if (!host_mmu_supervisor_windows() || cpl() == 3) return write ? 1 : 0;
        return write ? ((regs.CR0 & 0x10000u) ? 3 : 4) : 2;
    }

    [[nodiscard]] u8 host_mmu_alias_bit(bool write) const {
        return static_cast<u8>(1u << host_mmu_projection(write));
    }

    void host_mmu_set_windows(u8 *read, u8 *write, u64 span = 0) {
        host_mmu_window = read; host_mmu_write_window = write;
#if defined(PC_CI_SUPERVISOR_WINDOWS)
        host_mmu_user_window = read; host_mmu_projection_span = span;
        host_mmu_refresh_windows();
#else
#endif
    }

    void host_mmu_refresh_windows() {
#if defined(PC_CI_SUPERVISOR_WINDOWS) && !defined(PC_CI_ONE_WINDOW)
        if (host_mmu_projection_span) {
            host_mmu_window = host_mmu_user_window + host_mmu_projection(false) * host_mmu_projection_span;
            host_mmu_write_window = host_mmu_user_window + host_mmu_projection(true) * host_mmu_projection_span;
        }
#endif
#if defined(PC_PARA_VIEWS)
        if (host_mmu_projection_span) {
            const u32 view = !host_mmu_supervisor_windows() || cpl() == 3 ? 0 : (regs.CR0 & 0x10000u) ? 1 : 2;
            host_mmu_window = host_mmu_write_window = host_mmu_para_zero ? nullptr : host_mmu_user_window +
                (host_mmu_para_view_offset(host_mmu_projection_span, view) - host_mmu_para_view_offset(host_mmu_projection_span, 0));
            if (host_mmu_para_zero) {
                host_mmu_para_window = nullptr;
                if (view != host_mmu_para_index) {
                    host_mmu_para_index = view;
                    if (host_mmu_reproject) host_mmu_reproject(bus_ptr);
                }
            } else host_mmu_para_window = host_mmu_window;
        } else host_mmu_para_window = host_mmu_window == host_mmu_write_window ? host_mmu_window : nullptr;
#endif
    }

    template<bool RequireChain = true>
    bool host_mmu_translate(u32 linear, bool write, u32 &physical) {
        if ((RequireChain && !cached_chain_active) || access_cpl_active() ||
            !host_mmu_cpl_admitted())
            return false;
        if (!(regs.CR0 & 0x80000000u)) {
            physical = backing_physical(linear);
            return true;
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] ci_profile->note_xlate(linear, true);
#endif

#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        const u32 linear_page = linear >> 12;
        const u8 mapped = __atomic_load_n(&host_mmu_mapping_flags[linear_page],
                                           __ATOMIC_ACQUIRE);
        if (mapped) {
            const u8 permissions = host_mmu_permissions[linear_page];
            const bool user = cpl() == 3;
            if (user && !(permissions & 1)) pf(linear, write, true, 1);
            if (write && !(permissions & 2) && (user || (regs.CR0 & 0x10000u)))
                pf(linear, true, user, 1);
            if (write && !(permissions & 4)) {
                const u32 pte_address = host_mmu_pte_address[linear_page];
                u8 pte_low;
                if (const u8 *r = ram_at(pte_address, 1)) pte_low = *r;
                else pte_low = read8(bus_ptr, pte_address);
                wr_phys8(pte_address, pte_low | 0x40u);
                host_mmu_permissions[linear_page] = permissions | 4;
#if defined(PC_CI_RUNTIME_PROFILES)
                if (tlb_profile) [[unlikely]] tlb_profile->dirty_transitions++;
#endif

            }
            physical = host_mmu_mapped_physical(linear);
            return true;
        }
        physical = xlate(linear, write);
        const tlb_entry &entry = tlb[(linear >> 12) & 2047];
        host_mmu_pte_address[linear_page] = entry.pte_address;
        host_mmu_permissions[linear_page] = entry.permissions | 0x80u;
#else
        physical = xlate(linear, write);
#endif
        return true;
    }

    [[nodiscard]] bool native_device_translate(u32 linear, u32 size, bool write, u32 &physical) const {
        if (!tlb || !(regs.CR0 & 0x80000000u) || (linear & 0xFFFu) + size > 0x1000u) return false;
        const tlb_entry &entry = tlb[(linear >> 12) & 2047];
        if (entry.tag != (linear >> 12) + 1) return false;
        const bool user = cpl() == 3;
        if (user && !(entry.permissions & 1)) return false;
        if (write && (!(entry.permissions & 4) ||
                      (!(entry.permissions & 2) && (user || (regs.CR0 & 0x10000u))))) return false;
        physical = entry.physical_page | (linear & 0xFFFu);
        if (write && physical_page_sourced(physical)) return false;
        return !ram_at(physical, size);
    }

    [[nodiscard]] bool native_device_walk_quiet(u32 linear, bool write) const {
        if (!traits::isa386 || !(regs.CR0 & 0x80000000u)) return false;
        const u32 pde_a = backing_physical((regs.CR3 & 0xFFFFF000u) + ((linear >> 22) << 2));
        const u32 pde = peek_phys32(pde_a);
        if (!(pde & 1) || !(pde & 0x20)) return false;
        const bool user = cpl() == 3, protect = user || (regs.CR0 & 0x10000u);
        if (large_page(pde)) {
            if (large_page_reserved(pde) || (user && !(pde & 4))) return false;
            return !write || (((pde & 2) || !protect) && (pde & 0x40));
        }
        const u32 pte_a = backing_physical((pde & 0xFFFFF000u) + (((linear >> 12) & 0x3FFu) << 2));
        const u32 pte = peek_phys32(pte_a);
        if (!(pte & 1) || !(pte & 0x20) || (user && !((pde & 4) && (pte & 4)))) return false;
        return !write || ((((pde & 2) && (pte & 2)) || !protect) && (pte & 0x40));
    }

    void native_device_getter(u32 linear, const u32 *word, u32 zero, u32 nonzero) {
        native_getter_word = word; native_getter_zero = zero; native_getter_nonzero = nonzero; native_getter_linear = linear;
    }

    [[nodiscard]] u64 native_device_access(u32 linear, u32 size, u32 mode) {
        if (mode != 3 && !native_device_translate(linear, size, mode != 0, native_device_physical)) {
            u32 walked;
            if (!native_device_walk_quiet(linear, mode != 0) ||
                !host_mmu_translate<false>(linear, mode != 0, walked) ||
                !native_device_translate(linear, size, mode != 0, native_device_physical))
                return u64{1} << 63;
        }
        const decoded_cell *const cell = executing_cell;
        executing_cell = nullptr;
        const u32 physical = native_device_physical;
        u64 result = 0;
        if (mode < 2) {
            result = size == 1 ? read_physical<u8>(physical)
                   : size == 2    ? read_physical<u16>(physical)
                               : read_physical<u32>(physical);
        } else if (size == 1) {
            write_physical<u8>(physical, static_cast<u8>(native_device_value));
        } else if (size == 2) {
            write_physical<u16>(physical, static_cast<u16>(native_device_value));
        } else {
            write_physical<u32>(physical, static_cast<u32>(native_device_value));
        }
        executing_cell = cell;
        return result;
    }

    [[nodiscard]] u64 native_port_access(u16 port, u32 value, u32 mode) {
        const decoded_cell *const cell = executing_cell;
        executing_cell = nullptr;
        native_checked_write_self_invalidated = false;
        u64 result = 0;
        switch (mode) {
            case 0: result = io_r8(port); break;
            case 1: result = io_r16(port); break;
            case 2: result = io_r32(port); break;
            case 4: io_w8(port, static_cast<u8>(value)); break;
            case 5: io_w16(port, static_cast<u16>(value)); break;
            default: io_w32(port, value); break;
        }
        executing_cell = cell;
        native_narrow_settle();
        return result;
    }

    void native_narrow_settle() {
        if (native_checked_write_self_invalidated) {
            native_checked_write_self_invalidated = false;
            virtual_end() = true;
        }
    }

    void native_invlpg(u32 linear) {
        const decoded_cell *const cell = executing_cell;
        executing_cell = nullptr;
        native_checked_write_self_invalidated = false;
        invalidate_tlb(linear);
        executing_cell = cell;
        native_narrow_settle();
    }

    void native_sync_ts() {
#if defined(EMUSYNE_X64_PARA)
        if (native_fpu_guard_protect) {
            const i8 unavailable = (regs.CR0 & 0x0Cu) != 0;
            if (unavailable != native_fpu_guard_applied) {
                native_fpu_guard_applied = unavailable;
                native_fpu_guard_protect(unavailable);
            }
            return;
        }
        if (!native_real_ts) return;
        const u8 stopped = (regs.CR0 & 0x0Cu) != 0;
        if (stopped == native_guest_ts) return;
        native_guest_ts = stopped;
        x86_guest_ts = stopped;
        if (!stopped) {
            u16 cs;
            asm volatile("mov %%cs,%0" : "=r"(cs));
            if (!(cs & 3)) asm volatile("clts");
        }
#endif
    }

    void native_write_cr0(u32 value) {
        const u64 before = native_state_mask;
        const u32 before_cr0 = regs.CR0;
        const decoded_cell *const cell = executing_cell;
        executing_cell = nullptr;
        native_checked_write_self_invalidated = false;
        write_cr0(value);
        executing_cell = cell;
        native_narrow_settle();
        const u64 changed = native_state_mask ^ before;
        if ((native_real_ts ? changed & ~NSM_FPU_OK : changed) || ((before_cr0 ^ value) & ~0x8u)) virtual_end() = true;
    }

    [[nodiscard]] bool host_mmu_cached_translate(u32 linear, bool write, u32 &physical) const {
        if (!cached_chain_active ||
            !(regs.CR0 & 0x80000000u) || access_cpl_active() || !host_mmu_cpl_admitted() || !tlb)
            return false;
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        const u32 linear_page = linear >> 12;
        const u8 mapped = __atomic_load_n(&host_mmu_mapping_flags[linear_page],
                                           __ATOMIC_ACQUIRE);
        if (!(mapped & host_mmu_alias_bit(write))) return false;
        const tlb_entry &owner = tlb[linear_page & 2047];
        if (owner.tag != linear_page + 1) return false;
        const u8 permissions = host_mmu_permissions[linear_page];
        const bool user = cpl() == 3;
        if (user && !(permissions & 1)) return false;
        if (write && (!(permissions & 4) ||
                      (!(permissions & 2) && (user || (regs.CR0 & 0x10000u))))) return false;
        physical = host_mmu_mapped_physical(linear);
        return true;
#else
        const tlb_entry &entry = tlb[(linear >> 12) & 2047];
        if (entry.tag != (linear >> 12) + 1) return false;
        const bool user = cpl() == 3;
        if (user && !(entry.permissions & 1)) return false;
        if (write && (!(entry.permissions & 4) ||
                      (!(entry.permissions & 2) && (user || (regs.CR0 & 0x10000u))))) return false;
        physical = entry.physical_page | (linear & 0xFFFu);
        return true;
#endif
    }

    [[nodiscard]] bool host_mmu_window_maps(u32 linear, bool write, u32 &physical) const {
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        if (!cached_chain_active ||
            !(regs.CR0 & 0x80000000u) || access_cpl_active() || !host_mmu_cpl_admitted())
            return false;
        const u32 linear_page = linear >> 12;
        const u8 mapped = __atomic_load_n(&host_mmu_mapping_flags[linear_page], __ATOMIC_ACQUIRE);
        if (!(mapped & host_mmu_alias_bit(write))) return false;
        const u8 permissions = host_mmu_permissions[linear_page];
        const bool user = cpl() == 3;
        if (user && !(permissions & 1)) return false;
        if (write && (!(permissions & 4) ||
                      (!(permissions & 2) && (user || (regs.CR0 & 0x10000u))))) return false;
        physical = host_mmu_mapped_physical(linear);
        return true;
#else
        return host_mmu_cached_translate(linear, write, physical);
#endif
    }

    void host_mmu_refresh_tlb_host_page(u32 linear, u32 physical) {
        if (!tlb || !software_mmu_enabled) return;
        tlb_entry &cached = tlb[(linear >> 12) & 2047];
        if (cached.tag != (linear >> 12) + 1 || cached.host_page ||
            cached.physical_page != (physical & ~0xFFFu))
            return;
        cached.host_page = ram_at(cached.physical_page, 0x1000);
    }

    [[nodiscard]] bool host_mmu_code_page_store(u32 linear, u32 size, u32 &physical,
                                                bool &decoded) const {
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        if (!cached_chain_active || !(regs.CR0 & 0x80000000u) ||
            access_cpl_active() || !host_mmu_cpl_admitted() || !host_mmu_table_refs ||
            !host_mmu_fetch_a || !code_page_spans || (linear & 0xFFFu) > 0x1000u - size)
            return false;
        const u32 linear_page = linear >> 12;
        const u8 mapped = __atomic_load_n(&host_mmu_mapping_flags[linear_page], __ATOMIC_ACQUIRE);
        if (!(mapped & host_mmu_alias_bit(false))) return false;
        const u8 permissions = host_mmu_permissions[linear_page];
        const bool user = cpl() == 3;
        if ((user && !(permissions & 1)) || !(permissions & 4) ||
            (!(permissions & 2) && (user || (regs.CR0 & 0x10000u)))) return false;
        physical = host_mmu_mapped_physical(linear);
        const u32 page = physical >> 12;
        if (!host_mmu_physical_is_code(physical) || !ram_at(physical, size) ||
            host_mmu_table_refs[page] || host_mmu_fetch_a[page]) return false;
        const u32 off = physical & 0xFFFu, end = off + size - 1;
        u64 mask = 0;
        for (u32 chunk = off >> 6; chunk <= (end >> 6); chunk++) mask |= 1ull << chunk;
        decoded = (code_page_spans[page] & mask) && code_bytes_overlap(physical, size);
        return true;
#else
        return false;
#endif
    }

    // Win9x's actual switching convention: CR3 itself is normally unchanged, while the first
    // present private-arena PDE selects the process page tables. A/PWT/PCD changes do not change
    // an address-space mapping.
    [[nodiscard]] bool host_mmu_context_snapshot(u64 &key, u32 *pdes) const {
        if (!traits::isa386) return false;
        if (!(regs.CR0 & 0x80000000u)) {
            key = 0x8003000000000000ull;
            std::fill_n(pdes, 1024, 0u);
            return true;
        }
        const u32 directory = backing_physical(regs.CR3 & 0xFFFFF000u);
        u32 first_idx = 0, first_table = 0;
        const u8 *directory_ram = nullptr;
        if constexpr (std::endian::native == std::endian::little) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (!(native_lockstep && bus_ptr == this))
#endif
                directory_ram = ram_at(directory, 4096);
        }
        if (directory_ram) {
            memcpy(pdes, directory_ram, 4096);
            for (u32 idx = 1; idx < 512; ++idx) {
                const u32 pde = pdes[idx];
                if (pde & 1) {
                    first_idx = idx;
                    first_table = backing_physical(pde & 0xFFFFF000u);
                    break;
                }
            }
        } else {
            for (u32 idx = 0; idx < 1024; idx++) {
                const u32 pde = peek_phys32(directory + idx * 4);
                pdes[idx] = pde;
                if (!first_idx && idx > 0 && idx < 512 && (pde & 1)) {
                    first_idx = idx;
                    first_table = backing_physical(pde & 0xFFFFF000u);
                }
            }
        }
        key = first_idx ? (static_cast<u64>(first_idx) << 32) | first_table
                        : 0xFFFF000000000000ull | directory;
        key ^= static_cast<u64>(regs.CR4 & 0x10) << 43;
        key ^= static_cast<u64>(host_mmu_access_key()) << 48;
        return true;
    }

    [[nodiscard]] bool host_mmu_translation_table(u32 linear, u32 &table_page) const {
        if (!(regs.CR0 & 0x80000000u)) return false;
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
        const u32 linear_page = linear >> 12;
        if (!host_mmu_mapping_flags || !host_mmu_pte_address || !host_mmu_permissions ||
            !(host_mmu_permissions[linear_page] & 0x80u))
            return false;
        table_page = host_mmu_pte_address[linear_page] & 0xFFFFF000u;
        return true;
#else
        if (!tlb) return false;
        const tlb_entry &entry = tlb[(linear >> 12) & 2047];
        if (entry.tag != (linear >> 12) + 1) return false;
        table_page = entry.pte_address & 0xFFFFF000u;
        return true;
#endif
    }

    [[nodiscard]] bool host_mmu_fetch_table(u32 linear, u32 &table_page) const {
        if (!traits::isa386 || !(regs.CR0 & 0x80000000u)) return false;
        const u32 pde_a = backing_physical((regs.CR3 & 0xFFFFF000u) + ((linear >> 22) << 2));
        const u8 *ram = ram_at(pde_a, sizeof(u32));
        if (!ram) return false;
        u32 pde;
        std::memcpy(&pde, ram, sizeof pde);
        if (!(pde & 1)) return false;
        const u32 pte_a = backing_physical(large_page(pde)
            ? pde_a : (pde & 0xFFFFF000u) + (((linear >> 12) & 0x3FFu) << 2));
        table_page = pte_a & 0xFFFFF000u;
        return true;
    }

    [[nodiscard]] bool host_mmu_translation_live(u32 linear, u32 table_page) const {
        if (!tlb) return false;
        const u32 linear_page = linear >> 12;
        const tlb_entry &entry = tlb[linear_page & 2047];
        return entry.tag == linear_page + 1 &&
               (entry.pte_address & 0xFFFFF000u) == table_page;
    }

    [[nodiscard]] bool large_page(u32 pde) const {
        return traits::isa_pse && (regs.CR4 & 0x10) && (pde & 0x80);
    }

    [[nodiscard]] static bool large_page_reserved(u32 pde) {
        // PSE-36 is not advertised: bits 13..21 are reserved. P3 adds PAT at 12.
        return (pde & (traits::isa_pat ? 0x003fe000u : 0x003ff000u)) != 0;
    }

    [[nodiscard]] static u32 large_page_base(u32 lin, u32 pde) {
        return (pde & 0xffc00000u) | (lin & 0x003ff000u);
    }

    [[nodiscard]] bool host_mmu_probe_page(u32 linear, host_mmu_page_state &out) const {
        out = {};
        if (!traits::isa386 || !(regs.CR0 & 0x80000000u)) return false;
        const u32 pde_a = backing_physical((regs.CR3 & 0xFFFFF000u) + ((linear >> 22) << 2));
        out.directory_page = backing_physical(regs.CR3 & 0xFFFFF000u);
        const u32 pde = peek_phys32(pde_a);
        if (!(pde & 1)) return true;
        const bool large = large_page(pde);
        if (large && large_page_reserved(pde)) return true;
        out.table_page = large ? out.directory_page : backing_physical(pde & 0xFFFFF000u);
        const u32 pte_a = backing_physical(large ? pde_a : (pde & 0xFFFFF000u) + (((linear >> 12) & 0x3FFu) << 2));
        out.pte_address = pte_a;
        const u32 pte = large ? pde : peek_phys32(pte_a);
        if (!(pte & 1)) return true;
        out.physical_page = backing_physical(large ? large_page_base(linear, pde) : pte & 0xFFFFF000u);
        const bool user = (pde & pte & 4) != 0;
        const bool writable = (pde & pte & 2) != 0;
        const bool accessed = (pde & 0x20) && (pte & 0x20);
        out.permissions = static_cast<u8>((user ? 1 : 0) | (writable ? 2 : 0) |
                                          ((pte & 0x40) ? 4 : 0));
        const bool user_access = cpl() == 3;
        out.read_ready = (!user_access || user) && accessed;
        out.write_ready = out.read_ready &&
            (writable || (!user_access && !(regs.CR0 & 0x10000u))) && (pte & 0x40);
        out.user_read_ready = user && accessed;
        out.user_write_ready = out.user_read_ready && writable && (pte & 0x40);
        out.supervisor_read_ready = accessed;
        return true;
    }

    [[nodiscard]] bool host_mmu_physical_is_code(u32 physical) const {
        return code_page_state && code_page_state[physical >> 12] == 1;
    }

    [[nodiscard]] bool physical_page_sourced(u32 physical) const {
        return code_page_version && code_page_version[physical >> 12];
    }

    [[nodiscard]] bool host_mmu_fault_is_ci_site(u64 host_pc, const u64 *host_gprs) const {
        ci_fault::identity identity{};
        return host_pc && ci_fault::lookup(host_pc, host_gprs, identity) &&
               identity.cpu == reinterpret_cast<uintptr_t>(this);
    }

    [[nodiscard]] bool host_mmu_fault_memory_access(u64 host_pc, const u64 *host_gprs,
                                                    const u64 *host_vregs,
                                                    host_fault::access &out) const {
        out = {};
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
        if (native_fault_pins_published &&
            native_fault_memory_access(host_pc, host_gprs, host_vregs, out)) return true;
#endif
        ci_fault::identity identity{};
        if (!host_pc || !ci_fault::lookup(host_pc, host_gprs, identity) ||
            identity.cpu != reinterpret_cast<uintptr_t>(this) || !identity.cell) return false;
        u32 instruction{};
        memcpy(&instruction, reinterpret_cast<const void *>(host_pc), sizeof instruction);
        return host_fault::decode_ci_scalar(instruction, host_gprs, out);
    }

    [[nodiscard]] bool host_mmu_write_access_linear(const host_fault::access &access,
                                                    u32 fault_linear, u32 &linear) const {
        if (!access.size) return false;
        u64 base = reinterpret_cast<uintptr_t>(host_mmu_write_window);
        if (const u64 para = reinterpret_cast<uintptr_t>(host_mmu_para_window);
            (para || host_mmu_para_zero) && access.address >= para && access.address - para <= UINT32_MAX) base = para;
        if (access.address < base || access.address - base > UINT32_MAX) return false;
        const u64 start = access.address - base;
        if (start + access.size > (u64{1} << 32) || fault_linear < start ||
            static_cast<u64>(fault_linear) >= start + access.size) return false;
        linear = static_cast<u32>(start);
        return true;
    }

    [[nodiscard]] const u8 *host_mmu_fault_ram(u32 physical, u32 size) const {
        return ram_at(physical, size);
    }

    [[nodiscard]] bool host_mmu_fault_is_native() const { return native_executing; }
#if defined(PC_CI_RUNTIME_PROFILES)
    std::unordered_map<u64, u64> code_store_fault_sites, code_bump_sites, code_bump_targets;
    std::unordered_map<u64, u64> interrupt_census;
    [[nodiscard]] u64 profile_writer_key() const {
        const u32 eip = !native_executing && executing_cell
            ? decoded_cell_eip(*executing_cell) : regs.EIP;
        const u64 mode = (native_executing ? 1u : 0u) | (regs.F.VM ? 2u : 0u) |
                         ((regs.CR0 & 1) ? 4u : 0u) | (segd[SEG_CS].db ? 8u : 0u);
        return (mode << 32) | (segd[SEG_CS].base + eip);
    }

    void host_mmu_note_code_store() { code_store_fault_sites[profile_writer_key()]++; }
    void note_code_bump(u32 physical) {
        const u64 writer = profile_writer_key();
        code_bump_sites[writer]++;
        code_bump_targets[(writer >> 32 << 32) | physical]++;
    }
#else
    void host_mmu_note_code_store() {}
#endif
    [[nodiscard]] bool host_mmu_active_source_page(u32 physical) const {
        const u32 page = physical >> 12;
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || \
    defined(EMUSYNE_X64_PARA)
        if (native_executing)
            return !native_fault_artifact ||
                native_artifact_source_overlap(native_fault_artifact, page << 12, 4096);
#endif
        if (!(cached_chain_active || virtual_block_active) || !active_cached_block) return false;
        for (u32 n = 0; n < active_cached_block->page_count; ++n)
            if (active_cached_block->source_page(n) == page) return true;
        return false;
    }

    [[nodiscard]] bool host_mmu_active_source_overlap(u32 physical, u32 size) const {
        if (!size) return false;
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || \
    defined(EMUSYNE_X64_PARA)
        if (native_executing)
            return !native_fault_artifact ||
                native_artifact_source_overlap(native_fault_artifact, physical, size);
#endif
        return (cached_chain_active || virtual_block_active) && active_cached_block &&
               code_write_overlaps_owner_source(*active_cached_block, physical, size);
    }

    void host_mmu_commit_offsource_store(u32 physical, const u8 *bytes, u32 size) {
        u8 *const backing = ram_at(physical, size);
        assert(backing && bytes && size);
        memcpy(backing, bytes, size);
        bump_code_page_span<false>(physical, size);
    }

    [[nodiscard]] bool host_mmu_fault_source_store_resume(
        u64 host_pc, const u64 *host_gprs, u64 &resume_pc) const {
        if (native_executing) return false;
        ci_fault::identity identity{};
        if (!ci_fault::lookup(host_pc, host_gprs, identity) ||
            identity.cpu != reinterpret_cast<uintptr_t>(this) || !identity.cell) return false;
        const auto &cell = *reinterpret_cast<const decoded_cell *>(identity.cell);
        const u8 op = cell.opcode & 0xFE;
        const bool string = op == 0xA4 || op == 0xA6 || op == 0xAA ||
                            op == 0xAC || op == 0xAE || op == 0x6C || op == 0x6E;
        if (cell.rep && string && !identity.committed_exit_pc) return false;
        if (!identity.committed_exit_pc && cached_chain_active &&
            !can_install_ci_source_store_successor(
                reinterpret_cast<const decoded_cell *>(identity.cell))) return false;
        resume_pc = identity.committed_exit_pc ? identity.committed_exit_pc : host_pc + 4;
        return true;
    }

    void host_mmu_fault_source_store_committed(u64 host_pc, const u64 *host_gprs) {
        if (!cached_chain_active) return;
        ci_fault::identity identity{};
        if (!ci_fault::lookup(host_pc, host_gprs, identity) ||
            identity.cpu != reinterpret_cast<uintptr_t>(this) || !identity.cell)
            std::abort();
        if (!identity.committed_exit_pc &&
            !install_ci_source_store_successor(reinterpret_cast<decoded_cell *>(identity.cell)))
            std::abort();
    }

    void host_mmu_commit_source_store(u32 physical, const u8 *bytes, u32 size) {
        u8 *const backing = ram_at(physical, size);
        assert(backing && bytes && size);
        memcpy(backing, bytes, size);
        assert(!native_executing);
        bump_code_page_span(physical, size);
    }

    [[nodiscard]] bool host_mmu_release_inactive_code_page(u32 physical) {
        if (!code_page_version || !host_mmu_physical_is_code(physical) ||
            host_mmu_active_source_page(physical))
            return false;
        const u32 page = physical >> 12;
        if constexpr (host_dispatch)
            if (host_dispatch_code_write)
                host_dispatch_code_write(bus_ptr, page << 12, 0, code_page_version[page],
                                         HOST_DISPATCH_CODE_WRITE_BEGIN);
        u32 &version = code_page_version[page];
        if (++version == 0) version = 1;
        code_page_state[page] = 0;
        if constexpr (host_dispatch) {
            if (host_dispatch_code_write)
                host_dispatch_code_write(bus_ptr, page << 12, 0, version,
                                         HOST_DISPATCH_CODE_WRITE_COMMIT);
            else if (host_dispatch_invalidate)
                host_dispatch_invalidate(bus_ptr, page);
        }
        return true;
    }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    [[gnu::noinline, nodiscard]] bool host_mmu_rearm_code_pages(
        u32 first, u32 second = UINT32_MAX) requires(hot_slow);
#endif
#if defined(EMUSYNE_X64_PARA)
    [[nodiscard]] bool host_mmu_fault_store_access(u64 host_pc, const u64 *host_gprs,
                                                   u64 host_flags, const void *host_fxsave,
                                                   host_fault::access &out) const {
        if (!host_pc || !host_gprs) return false;
        if (native_executing) {
            if (!native_fault_generated) return false;
        } else {
            ci_fault::identity identity{};
            if (!ci_fault::lookup(host_pc, host_gprs, identity) ||
                identity.cpu != reinterpret_cast<uintptr_t>(this) || !identity.cell) return false;
        }
        return host_fault::decode_x64_access(reinterpret_cast<const u8 *>(host_pc), host_gprs,
                                            host_flags, static_cast<const u8 *>(host_fxsave), out,
                                            reinterpret_cast<uintptr_t>(host_mmu_para_window));
    }

    [[nodiscard]] bool host_mmu_set_source_exit(u64 host_pc) {
        if (!native_executing || !native_fault_generated || !native_fault_cell_end) return false;
        host_mmu_clear_source_exit();
        if (native_fault_cell_end == 0xffffu) return true;
        native_source_exit_pc = host_pc + native_fault_cell_end;
        native_source_exit_next = native_fault_cell_next;
        native_source_exit_charge = native_fault_cell_charge;
        native_source_exit_ip16 = native_fault_cell_ip16;
        native_source_exit_c1_clear = native_fault_cell_c1_clear;
        native_source_exit_pending = true;
        asm volatile("movq %0, %%dr0\n\tmovq %1, %%dr7"
                     ::"r"(native_source_exit_pc), "r"(u64{1}) : "memory"); // L0, execute
        return true;
    }

    void host_mmu_clear_source_exit() {
        if (!native_source_exit_pending) return;
        native_source_exit_pending = false;
        asm volatile("movq %0, %%dr7\n\tmovq %0, %%dr6" ::"r"(u64{0}) : "memory");
    }

    [[nodiscard]] bool host_mmu_source_exit_trap(u64 pc, u64 *gprs, u64 *resume_pc) {
        u64 dr6{};
        asm volatile("movq %%dr6, %0" : "=r"(dr6));
        if (!native_source_exit_pending || !(dr6 & 1u) || pc != native_source_exit_pc) return false;
        host_mmu_clear_source_exit();
        u32 eip = static_cast<u32>(gprs[11]) + native_source_exit_next;
        if (native_source_exit_ip16) eip &= 0xffffu;
        regs.EIP = eip;
        if (native_source_exit_c1_clear) fpu.sw &= static_cast<u16>(~X87::SW_C1);
        virtual_end() = true;
        gprs[13] += native_source_exit_charge;
        const u64 boundary = reinterpret_cast<uintptr_t>(native_host_dispatch_forced_boundary);
        gprs[14] = boundary;
        *resume_pc = boundary;
        return true;
    }

    void host_mmu_commit_source_store(u32 physical, const u8 *bytes, u32 size, u16 mask) {
        u8 *const backing = ram_at(physical, size);
        for (u32 n = 0; n < size; ++n)
            if (mask >> n & 1u) backing[n] = bytes[n];
        bump_code_page_span<false>(physical, size);
    }

    [[nodiscard]] u32 host_mmu_fault_store_origin(u64 host_pc, const u64 *host_gprs) const {
        if (native_executing) return native_fault_generated ? 0 : 1;
        ci_fault::identity identity{};
        return host_gprs && ci_fault::lookup(host_pc, host_gprs, identity) ? 2 : 3;
    }

    void host_mmu_commit_offsource_store(u32 physical, const u8 *bytes, u32 size, u16 mask) {
        u8 *const backing = ram_at(physical, size);
        for (u32 n = 0; n < size; ++n)
            if (mask >> n & 1u) backing[n] = bytes[n];
        bump_code_page_span<false>(physical, size);
    }
#endif
    void host_mmu_promote_code_store_cell(bool skip_strings = false) {
        if (native_executing) {
            if (!native_fault_artifact || native_fault_ci_cell == UINT32_MAX) return;
            if (skip_strings &&
                native_artifact_cell_is_string(native_fault_artifact, native_fault_ci_cell))
                return;
            for (u32 n = 0; n < native_store_promotion_count; ++n)
                if (native_store_promotion[n].artifact == native_fault_artifact &&
                    native_store_promotion[n].cell == native_fault_ci_cell) return;
            if (native_store_promotion_count < std::size(native_store_promotion))
                native_store_promotion[native_store_promotion_count++] =
                    {native_fault_artifact, native_fault_ci_cell};
            return;
        }
        if (!active_cached_block || !executing_cell) return;
        if (skip_strings && string_opcode(executing_cell->opcode)) return;
        const auto *first = active_cached_block->cells.data();
        if (executing_cell < first) return;
        const size_t index = static_cast<size_t>(executing_cell - first);
        if (index < active_cached_block->cells.size() &&
            active_cached_block->instruction_slot(static_cast<u32>(index)))
            promote_ci_checked_write(*active_cached_block, static_cast<u32>(index));
    }

    [[nodiscard]] bool host_mmu_fault_cell_is_string() const {
        if (native_executing)
            return native_fault_artifact && native_fault_ci_cell != UINT32_MAX &&
                   native_artifact_cell_is_string(native_fault_artifact, native_fault_ci_cell);
        return active_cached_block && executing_cell && string_opcode(executing_cell->opcode);
    }
#if defined(PC_CI_ONE_WINDOW)
    [[nodiscard]] bool host_mmu_fault_cell_writes(u32 linear) const {
        if (native_executing)
            return native_fault_artifact && native_fault_ci_cell != UINT32_MAX &&
                   native_artifact_cell_writes(native_fault_artifact, native_fault_ci_cell, linear);
        return native_fault_guest_eip_valid && executing_cell && cell_writes_at(*executing_cell, linear);
    }

    template<typename Cell> [[nodiscard]] bool cell_writes_at(const Cell &cell, u32 linear) const {
        if (cell.has_modrm && cell.ea.is_reg) return false;
        const u32 reg = (cell.modrm >> 3) & 7;
        if (cell.opcode == 0x0F) {
            switch (cell.opcode2) {
                case 0x00: return reg < 2; // SLDT, STR
                case 0x01: return reg < 2 || reg == 4; // SGDT, SIDT, SMSW
                case 0x11: case 0x13: case 0x17: case 0x29: case 0x2B: // MOVUPS and the other SSE stores
                case 0x7F: case 0xC3: case 0xD6: case 0xE7: // MOVQ, MOVNTI, MOVNTQ
                case 0xA4: case 0xA5: case 0xAC: case 0xAD: // SHLD, SHRD
                case 0xAB: case 0xB3: case 0xBB: // BTS, BTR, BTC
                case 0xB0: case 0xB1: case 0xC0: case 0xC1: // CMPXCHG, XADD
                    return true;
                case 0x7E: return cell.rep != 0xF3; // MOVD to memory; F3 is MOVQ's load
                case 0xAE: return reg == 0 || reg == 3; // FXSAVE, STMXCSR
                case 0xBA: return reg >= 5; // BTS, BTR, BTC by an immediate
                case 0xC7: return reg == 1; // CMPXCHG8B
                default: return (cell.opcode2 & 0xF0) == 0x90; // SETcc
            }
        }
        switch (cell.opcode) {
            case 0x80: case 0x81: case 0x82: case 0x83: return reg != 7; // not CMP
            case 0x86: case 0x87: case 0x88: case 0x89: case 0x8C: // XCHG, MOV
            case 0xA2: case 0xA3: case 0xC6: case 0xC7: // MOV
            case 0xD0: case 0xD1: // shifts and rotates by 1
            case 0x6C: case 0x6D: case 0xAA: case 0xAB: // INS, STOS
                return true;
            case 0xC0: case 0xC1: return (cell.immediate0 & 31) != 0;
            case 0xD2: case 0xD3: return (regs.ECX & 31) != 0;
            case 0x8F: return linear - segd[SEG_SS].base - regs.ESP >= 4; // POP: its stack is only read
            case 0xD9: return reg == 2 || reg == 3 || reg >= 6; // FST, FSTP, FNSTENV, FNSTCW
            case 0xDB: return (reg >= 1 && reg <= 3) || reg == 7; // FISTTP, FIST, FISTP, FSTP m80
            case 0xDD: case 0xDF: return (reg >= 1 && reg <= 3) || reg >= 6; // those, FNSAVE, FNSTSW, FBSTP, FISTP m64
            case 0xF6: case 0xF7: return reg == 2 || reg == 3; // NOT, NEG
            case 0xFE: case 0xFF: return reg < 2; // INC, DEC
            default: return cell.opcode < 0x38 && (cell.opcode & 7) < 2; // the ALU's r/m,r forms, not CMP
        }
    }
#endif
    [[nodiscard]] bool host_mmu_physical_hits_code_chunk(u32 physical) const {
        return code_page_spans &&
               (code_page_spans[physical >> 12] & (1ull << ((physical & 0xFFFu) >> 6)));
    }
#if !defined(__aarch64__)
    [[nodiscard]] bool host_mmu_begin_code_write(u32 physical) {
#if defined(PC_CI_RAW_WINDOW_WRITES) || \
    defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#if !defined(PC_CI_RAW_WINDOW_WRITES)
        if constexpr (!hot_slow) return false;
#endif
        if (!code_page_state || !code_page_version) return false;
        const u32 page = physical >> 12;
        if (code_page_state[page] != 1 ||
            host_mmu_code_write_retry_page != 0xFFFF'FFFFu)
            return false;

        code_page_state[page] = 2;
        host_mmu_code_write_retry_page = page;
        host_mmu_code_write_dispatch_committed = false;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if constexpr (host_dispatch) {
            if (host_dispatch_code_write)
                host_dispatch_code_write(bus_ptr, page << 12, 0, code_page_version[page],
                                         HOST_DISPATCH_CODE_WRITE_BEGIN);
            else if (host_dispatch_invalidate)
                host_dispatch_invalidate(bus_ptr, page);
        }
#endif
        u32 &version = code_page_version[page];
        if (++version == 0) version = 1;
        return true;
#else
        return false;
#endif
    }

    void host_mmu_finish_code_write(u32 physical_page) {
        if (!code_page_state || host_mmu_code_write_retry_page != physical_page) return;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if constexpr (host_dispatch)
            if (!host_mmu_code_write_dispatch_committed && host_dispatch_code_write) {
                u32 &version = code_page_version[physical_page];
                if (++version == 0) version = 1;
                host_dispatch_code_write(bus_ptr, physical_page << 12, 0, version,
                                         HOST_DISPATCH_CODE_WRITE_COMMIT);
            }
#endif
        u8 &state = code_page_state[physical_page];
        host_mmu_code_write_retry_page = 0xFFFF'FFFFu;
        host_mmu_code_write_dispatch_committed = false;
        if (state == 3) {
            state = 1;
            if (host_mmu_code_page) host_mmu_code_page(bus_ptr, physical_page);
        } else {
            state = 0;
        }
    }

    void host_mmu_cancel_code_write(u32 physical_page) {
        if (!code_page_state || host_mmu_code_write_retry_page != physical_page) return;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if constexpr (host_dispatch)
            if (host_dispatch_code_write)
                host_dispatch_code_write(bus_ptr, physical_page << 12, 0,
                                         code_page_version[physical_page],
                                         HOST_DISPATCH_CODE_WRITE_CANCEL);
#endif
        code_page_state[physical_page] = 1;
        if (host_mmu_code_page) host_mmu_code_page(bus_ptr, physical_page);
        host_mmu_code_write_retry_page = 0xFFFF'FFFFu;
        host_mmu_code_write_dispatch_committed = false;
    }
#endif
    [[noreturn]] void host_mmu_bail(bool demote_block = true) {
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
        native_gpr_pins_live = false;
#endif
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
        native_fault_pins_published = false;
#endif
        apply_native_top_adjust();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        const u8 bail_entry_mode = cached_block_mode();
        const bool bail_entry_restart = restart_eip_only;
#endif
        restore_restart_regs();
        // RF clears only after the next successful instruction.
        if constexpr (traits::isa386)
            if (regs.F.RF) rf_pending_clear = true;
        bool resume_code_write_ci = false;
        if (native_interrupt_stop) {
        } else if (demote_block) {
            native_checked_memory_bails++;
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            if (native_fault_artifact) {
                native_checked_memory_owner_exact++;
                if (!active_cached_block || active_cached_block->native != native_fault_artifact)
                    native_checked_memory_owner_hardlink++;
                else
                    mark_ci_checked_memory(*active_cached_block);
                native_checked_memory_pending = native_fault_artifact;
                native_bail_once = true;
                native_force_checked_ci_once = true;
            } else if (active_cached_block) {
                native_checked_memory_owner_active++;
                mark_ci_checked_memory(*active_cached_block);
                if (active_cached_block->native_live && active_cached_block->native)
                    native_checked_memory_pending = active_cached_block->native;
            } else {
                native_checked_memory_owner_missing++;
            }
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
            if (native_executing && !native_fault_ci_owner && native_fault_site_meta)
                native_fault_helper_reconstruct_current();
#endif
            const bool reconstructed_native = native_executing;
            auto *owner = reconstructed_native
                              ? static_cast<decoded_block *>(native_fault_ci_owner)
                              : active_cached_block;
            u32 fault_cell = reconstructed_native ? native_fault_ci_cell : UINT32_MAX;
            if (!reconstructed_native && owner && executing_cell) {
                for (u32 n = 0; n < owner->cells.size(); n++) {
                    if (executing_cell != &owner->cells[n]) continue;
                    fault_cell = n;
                    break;
                }
            }
            u32 byte_offset = 0;
            u32 static_prefix = 0;
            u32 retired_prefix = 0;
            bool valid = virtual_block_active && rep_master_cycles && owner && owner->valid &&
                         owner->mode == cached_block_mode() &&
                         owner->instruction_prefix(fault_cell, byte_offset, static_prefix, retired_prefix);
            if (valid) {
                valid = owner->start_linear + byte_offset ==
                        segd[SEG_CS].base + regs.EIP;
                if (reconstructed_native)
                    valid = valid && static_prefix == native_settle_prefix;
            }
            if (valid) {
                native_checked_memory_site_owner = owner;
                native_checked_memory_site_cell = fault_cell;
                if (reconstructed_native) native_checked_memory_owner_exact++;
                else native_checked_memory_owner_active++;
                native_force_checked_ci_once = false;
                active_cached_block = owner;
                cached_block_start_eip = regs.EIP - byte_offset;
                cached_cell_index = fault_cell;
                cached_cell_offset = byte_offset;
                native_burst_ci = owner;
                native_burst_ci_cell = fault_cell;
                if (!reconstructed_native) native_settle_prefix = static_prefix;
                native_memory_reflect_ci_resume_pending = true;
                native_bail_once = false;
                virtual_end() = false;
                resume_code_write_ci = true;
                native_memory_reflect_ci_resume_armed++;
            } else {
                native_memory_reflect_ci_resume_rejected++;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                fprintf(stderr, "[NFAULT-BAIL] entry-mode=%02x restored-mode=%02x "
                                "restart=%u saved-iopl=%u delivering=%u\n",
                        bail_entry_mode, cached_block_mode(), bail_entry_restart,
                        start_regs.F.IOPL, d.delivering);
#endif
                fprintf(stderr,
                        "[x86] fatal: reflected access lost exact CI resume "
                        "native=%u vb=%u sched=%u owner=%p valid=%u cell=%u/%u "
                        "cells=%zu mode=%02x/%02x eip=%08x owner-eip=%08x+%u "
                        "prefix=%u/%u helper=%llu/%llu kind=%u ret=%016llx\n",
                        reconstructed_native ? 1u : 0u, virtual_block_active ? 1u : 0u,
                        rep_master_cycles ? 1u : 0u, static_cast<void *>(owner),
                        owner && owner->valid ? 1u : 0u, fault_cell,
                        owner ? owner->instruction_count : 0u,
                        owner ? owner->cells.size() : 0u,
                        owner ? owner->mode : 0u, cached_block_mode(), regs.EIP,
                        owner ? owner->start_linear : 0u, byte_offset,
                        static_prefix, native_settle_prefix,
                        static_cast<unsigned long long>(native_fault_helper_reconstruct_hits),
                        static_cast<unsigned long long>(native_fault_helper_reconstruct_misses),
                        native_fault_helper_last_kind,
                        static_cast<unsigned long long>(native_fault_helper_last_return_pc));
                abort();
            }
#endif
        } else {
            native_checked_write_bails++;
            void *writer_artifact = native_fault_artifact;
            if (writer_artifact) native_checked_write_owner_exact++;
            else if (active_cached_block) {
                native_checked_write_owner_active++;
                writer_artifact = active_cached_block->native;
            } else native_checked_write_owner_missing++;
            auto *const writer_owner = native_executing
                ? static_cast<decoded_block *>(native_fault_ci_owner)
                : active_cached_block;
            u32 writer_cell = native_executing ? native_fault_ci_cell : UINT32_MAX;
            if (!native_executing && writer_owner && executing_cell) {
                for (u32 n = 0; n < writer_owner->cells.size(); n++) {
                    if (executing_cell != &writer_owner->cells[n]) continue;
                    writer_cell = n;
                    break;
                }
            }
#if !defined(__aarch64__) && !defined(EMUSYNE_X64_PARA)
            native_checked_write_pending = writer_artifact;
            native_checked_write_site_owner = writer_owner;
            native_checked_write_pending_cell = writer_cell;
#endif
            native_code_write_land_pending = true;
            native_bail_once = native_executing;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
            auto *const owner = writer_owner;
            u32 fault_cell = writer_cell;
            u32 byte_offset = 0;
            u32 static_prefix = 0;
            u32 retired_prefix = 0;
            bool valid = virtual_block_active && cached_chain_active &&
                         cached_chain_master_cycles && owner && owner->valid &&
                         owner->mode == cached_block_mode() &&
                         owner->instruction_prefix(fault_cell, byte_offset, static_prefix, retired_prefix);
            if (valid) {
                const u32 linear = segd[SEG_CS].base + regs.EIP;
                valid = owner->start_linear + byte_offset == linear;
                if (native_executing)
                    valid = valid && static_prefix == native_settle_prefix;
                else
                    valid = valid && owner == active_cached_block && executing_cell &&
                            static_prefix >= cached_chain_settled_cycles;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                if (!native_executing)
                    valid = valid && retired_prefix >= cached_chain_settled_cells;
#endif
            }
            if (valid) {
                active_cached_block = owner;
                cached_block_start_eip = regs.EIP - byte_offset;
                cached_cell_index = fault_cell;
                cached_cell_offset = byte_offset;
                native_burst_ci = owner;
                native_burst_ci_cell = fault_cell;
                if (!native_executing) native_settle_prefix = static_prefix;
                native_code_write_ci_resume_pending = true;
                native_bail_once = false;
                virtual_end() = false;
                resume_code_write_ci = true;
                native_code_write_ci_resume_armed++;
            } else {
                native_code_write_ci_resume_rejected++;
                if (!owner) native_code_write_ci_resume_missing_owner++;
                else native_code_write_ci_resume_bad_contract++;
            }
#endif
        }
        native_fault_ci_owner = nullptr;
        native_fault_ci_cell = UINT32_MAX;
        native_burst_prev = nullptr;
        native_dispatch_validation_owner = nullptr;
        if (!resume_code_write_ci) {
            native_burst_ci = nullptr;
            native_burst_ci_cell = UINT32_MAX;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            cached_chain_settled_cells = 0;
#endif
            cached_chain_settled_cycles = 0;
            native_code_write_ci_resume_pending = false;
            native_memory_reflect_ci_resume_pending = false;
            native_code_write_ci_resume_exit_after_retry = false;
            virtual_end() = true;
        }
        X86_HOST_MMU_LONGJMP(active_fault_context());
    }

    void begin_virtual_block() {
        virtual_block_active = true;
        native_settle_dynamic = 0;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (flag_profile) [[unlikely]] flag_profile->begin_block();
#endif

        begin_cached_block();
    }

    void begin_scheduler_slice(u64 *master_cycles, const i64 *next_event,
                               u64 fallback_deadline) {
        rep_master_cycles = master_cycles;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (block_hotness_profile) {
            if (!block_profile_window_started) {
                block_profile_window_started = true;
                block_profile_first_master = *master_cycles;
            }
            block_profile_last_master = *master_cycles;
        }
#endif
        rep_next_event = next_event;
        rep_fallback_deadline = fallback_deadline;
#if defined(EMUSYNE_X64_PARA)
        native_start_deadline_limit = UINT64_MAX;
#endif
        refresh_scheduler_deadline();
    }

    void refresh_scheduler_deadline() {
        if (!rep_master_cycles) return;
        const i64 next = rep_next_event ? *rep_next_event : -1;
        cached_chain_deadline = next >= 0 ? static_cast<u64>(next)
            : std::min<u64>(rep_fallback_deadline, static_cast<u64>(INT64_MAX));
#if defined(EMUSYNE_X64_PARA)
        cached_chain_deadline = std::min(cached_chain_deadline, native_start_deadline_limit);
#endif
    }

    void end_scheduler_slice() {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (block_hotness_profile && rep_master_cycles)
            block_profile_last_master = std::max(block_profile_last_master, *rep_master_cycles);
#endif
        rep_master_cycles = nullptr;
        rep_next_event = nullptr;
    }
    enum class forced_exit : u8 { retry, memory, checkpoint, already };
    bool dynamic_timing{};
    bool wait_loops_idle{};
    bool region_supervisor_memory{};
    void set_wait_loops_idle(bool idle) {
        if (idle == wait_loops_idle) return;
        wait_loops_idle = idle;
        native_board_policy_changed();
    }

    void set_region_supervisor_memory(bool supervisor) {
        if (supervisor == region_supervisor_memory) return;
        region_supervisor_memory = supervisor;
        native_board_policy_changed();
    }

    void set_dynamic_timing(bool dynamic, bool paced) {
        const bool was_free = dynamic_timing && !dynamic_paced;
        dynamic_paced = paced;
        if (dynamic != dynamic_timing) {
            dynamic_timing = dynamic;
            dynamic_break_pending = false;
            native_dynamic_timing_changed();
        } else if (dynamic && !dynamic_count_cycles && was_free != !paced) {
            native_dynamic_timing_changed();
        }
        if (was_free != (dynamic && !paced)) hypercall_cost_changed();
    }
    bool dynamic_count_cycles{true};
    void set_dynamic_count_cycles(bool count) {
        if (count == dynamic_count_cycles) return;
        dynamic_count_cycles = count;
        if (dynamic_timing && !dynamic_paced) native_dynamic_timing_changed();
    }

    [[nodiscard]] bool native_charges_cycles() const { return !dynamic_timing || dynamic_paced || dynamic_count_cycles; }
    void hypercall_cost_changed() {
        native_hypercall_header header{};
        memcpy(&header, hypercall_acceleration.bytes.data(), sizeof header);
        if (!header.registered || !header.image_size) return;
        const u32 first = header.image_base & ~0xFFFu;
        const u32 span = header.image_base - first + header.image_size;
        for (u32 offset = 0; offset < span; offset += 0x1000) {
            u32 physical;
            if (peek_translate(first + offset, physical)) code_was_written(physical & ~0xFFFu, 0x1000);
        }
    }

    void set_cpu_clock(u64 value) { cycles = value; }
    bool dynamic_paced{};
    u64 (*dynamic_counter)(){};
    void (*dynamic_host_work)(void *opaque, u64 began){};
    void *dynamic_host_work_opaque{};
    u64 dynamic_host_work_min{};
    u64 dynamic_host_work_began{};
    u32 dynamic_host_work_depth{};
    void host_work_begin() {
        if (dynamic_host_work && !dynamic_host_work_depth++) dynamic_host_work_began = dynamic_counter();
    }

    void host_work_end() {
        if (!dynamic_host_work_depth || --dynamic_host_work_depth || !dynamic_host_work) return;
        if (dynamic_counter() - dynamic_host_work_began > dynamic_host_work_min)
            dynamic_host_work(dynamic_host_work_opaque, dynamic_host_work_began);
    }

    void host_work_abandoned() {
        if (!dynamic_host_work_depth) return;
        dynamic_host_work_depth = 1;
        host_work_end();
    }
    struct host_work_scope {
        core &cpu;
        explicit host_work_scope(core &c) : cpu(c) { cpu.host_work_begin(); }
        ~host_work_scope() { cpu.host_work_end(); }
        host_work_scope(const host_work_scope &) = delete;
        host_work_scope &operator=(const host_work_scope &) = delete;
    };
    u64 dynamic_tsc_counter_start{}, dynamic_tsc_base{}, dynamic_tsc_per_tick{};
    [[nodiscard]] u64 dynamic_timestamp_at(u64 counter) const {
        return dynamic_tsc_base + static_cast<u64>(
            static_cast<unsigned __int128>(counter - dynamic_tsc_counter_start) *
            dynamic_tsc_per_tick >> 32);
    }

    template<class Cell> [[nodiscard]] u64 ci_timestamp(const Cell *cell) const {
        return dynamic_timing ? dynamic_timestamp_at(dynamic_counter())
                             : timestamp_cycles(ci_instruction_cycles(cell));
    }

    [[nodiscard]] u64 ci_timestamp() const { return ci_timestamp(executing_cell); }
    bool dynamic_break_pending{};
    i64 dynamic_forced_budget{};
    const volatile u64 *dynamic_poll_target{};
    u64 dynamic_poll_stops{};
    bool dynamic_checkpoint_deferred{};
    [[nodiscard]] bool dynamic_poll_due() {
        const volatile u64 *const word = dynamic_poll_target;
        if (!word) return false;
        u64 target = *word;
        if (!target || dynamic_counter() < target) return false;
        if (!__atomic_compare_exchange_n(const_cast<u64 *>(word), &target, u64{0}, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            return false;
        dynamic_break_pending = true;
        dynamic_poll_stops++;
        return true;
    }

    void dynamic_poll_native() {
        const volatile u64 *const word = dynamic_poll_target;
        if (!word || dynamic_break_pending) return;
        const u64 target = *word;
        if (!target || dynamic_counter() < target) return;
        dynamic_break_pending = true;
        dynamic_poll_native_breaks++;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if constexpr (hot_slow)
            if (native_host_dispatch_slow_aperture && native_host_dispatch_fallback) {
                native_host_dispatch_user_key_valid = false;
                native_host_dispatch_active_bank = NATIVE_HOST_DISPATCH_SLOW_BANK;
                native_host_dispatch_aperture = native_host_dispatch_slow_aperture;
            }
#endif
    }
    u64 dynamic_poll_native_breaks{};
    void dynamic_request_break() {
        dynamic_break_pending = true;
        native_mask_refresh();
    }

    [[nodiscard]] u64 interrupted_deadline() const { return cached_chain_deadline; }
    void restore_interrupted_deadline(u64 deadline) { cached_chain_deadline = deadline; }
    void dynamic_clear_break() {
        dynamic_checkpoint_deferred = false;
        if (!dynamic_break_pending) return;
        dynamic_break_pending = false;
        native_mask_refresh();
    }

    template<class Registers>
    forced_exit force_scheduler_deadline(u64 host_pc, bool generated_code,
                                         const Registers &registers) {
        if (!rep_master_cycles) return forced_exit::retry;
        dynamic_break_pending = true;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if constexpr (hot_slow)
            if (native_host_dispatch_slow_aperture && native_host_dispatch_fallback) {
                native_host_dispatch_user_key_valid = false;
                native_host_dispatch_active_bank = NATIVE_HOST_DISPATCH_SLOW_BANK;
                native_host_dispatch_aperture = native_host_dispatch_slow_aperture;
            }
#endif
        rep_count = 0;
        if (!native_executing) {
            if (!cached_chain_deadline) return forced_exit::already;
            cached_chain_deadline = 0;
            return forced_exit::memory;
        }
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || \
    defined(EMUSYNE_X64_PARA)
#if defined(EMUSYNE_X64_PARA)
        if (!dynamic_checkpoint_deferred) {
            dynamic_checkpoint_deferred = true;
            return forced_exit::already;
        }
        if (generated_code)
            return registers.protect_checkpoint() ? forced_exit::checkpoint : forced_exit::already;
        return forced_exit::already;
#else
        if (!dynamic_checkpoint_deferred) {
            dynamic_checkpoint_deferred = true;
            return forced_exit::already;
        }
        return registers.protect_checkpoint() ? forced_exit::checkpoint : forced_exit::retry;
#endif
#else
#endif
        return forced_exit::retry;
    }

    void dynamic_checkpoint(u32 page_offset, u64 host_pc, u64 *gprs) {
        dynamic_checkpoint_hits++;
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || \
    defined(EMUSYNE_X64_PARA)
        if (page_offset == 4096 - 24) {
            if (u64 *const left = native_rep_checkpoint_count(host_pc, gprs)) *left = 0;
            return;
        }
        u64 *const count = page_offset == 4096 - 8 ? &gprs[native_budget_hreg]
#if defined(__aarch64__)
                         : page_offset == 4096 - 16 ? &gprs[13]
#endif
                         : nullptr;
        if (!count) return;
        const i64 budget = static_cast<i64>(*count);
        if (budget >= 0) return;
        *count = 0;
        dynamic_forced_budget = budget;
#else
#endif
    }
    u64 dynamic_checkpoint_hits{};
    void dynamic_shift_cycles(u64 delta) { cycles += delta; }
    u64 wait_loop_cycles{};
    u64 wait_idle_ticks{};
    u64 wait_idles{};
    u64 take_wait_loop_cycles() {
        const u64 cycles = wait_loop_cycles;
        wait_loop_cycles = 0;
        return cycles;
    }

    i64 take_dynamic_forced_budget() {
        const i64 budget = dynamic_forced_budget;
        dynamic_forced_budget = 0;
        return budget;
    }

    void end_virtual_block() {
        end_cached_block();
        virtual_block_active = false;
        native_executing = false;
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
        native_fault_pins_published = false;
#endif
        native_settle_dynamic = 0;
        end_scheduler_slice();
    }

    [[nodiscard]] bool virtual_block_is_active() const { return virtual_block_active; }
    [[nodiscard]] bool has_native_code_write_ci_resume() const {
        return native_code_write_ci_resume_pending ||
               native_memory_reflect_ci_resume_pending;
    }

    [[nodiscard]] bool ends_virtual_block() const { return virtual_end(); }
    [[nodiscard]] bool interrupts_enabled() const { return regs.F.IF && !interrupt_inhibit; }
    void request_pending_interrupt_boundary() {
        if (interrupt_boundary &&
            (pin_NMI || (pin_INTR && regs.F.IF && !interrupt_inhibit)))
            interrupt_boundary(bus_ptr);
    }

    bool halted{};
    // A board's hypercall asked that the next HLT wake after the scheduler's next event too, not only on an interrupt.
    bool halt_wakes_at_event{};
    bool interrupt_inhibit{}; // STI and SS loads defer maskable IRQ recognition by one instruction
    bool pin_INTR{};
    bool pin_NMI{};
    bool rf_pending_clear{}; // IRET/task-switch RF survives through the following instruction
    u8 wait_parked{};
    u32 wait_cycle_from{};
    i64 wait_cycle_budget{};
    // The lap under way did something a later one might not: a wait's laps are not told alike by their cycles.
    void clear_wait_mark() { wait_cycle_from = 0; }
    REGS regs{};
    X87::core fpu{};
    struct alignas(16) xmm_register { u32 lane[4]{}; };
    xmm_register xmm[8]{};
    u32 mxcsr{0x1F80};
    u64 tsc_offset{};
    u32 msr_sysenter_cs{};
    u32 msr_sysenter_esp{};
    u32 msr_sysenter_eip{};
    mtrr_state mtrr{};
    pat_state pat{};
    p6_apic_base_state apic_base{};
    p6_poweron_state p6_poweron{};
    p6_l2_state p6_l2{};

    // The reserved 0F FF encoding remains architectural #UD.
    void *hyper_ctx{};
    bool (*hypercall)(void *ctx, u8 fn){};
    bool call_hypercall(u8 fn) {
        const bool claimed = hypercall(hyper_ctx, fn);
        fpu.apply_host_control();
        return claimed;
    }
    x86_native_hypercall_plan_t native_hypercall_planner{};
    void set_native_hypercall_planner(x86_native_hypercall_plan_t planner);
    native_hypercall_area hypercall_acceleration{};
    // per-segment descriptor cache: updated ONLY by explicit segment loads (set_seg). Real-mode
    // loads set base=sel<<4 and leave limit/attrs (unreal mode); PM loads read the GDT. The
    // selector REGISTER and the cached base may legitimately diverge (LOADALL, PM exit).
    struct SEGD {
        u32 base{}, limit{0xFFFF};
        bool db{};
        bool wr{true};
        bool ed{};
        bool flat{};
        bool flat_write{};
        // Null data selectors and the raw selector image loaded at a task-switch commit have no
        // usable descriptor cache until qualification succeeds.
        bool valid{true};
        u8 pl{};
    } segd[6]{}; // db=D/B, wr=writable, ed=expand-down, pl=cached privilege (CS holds CPL)
    [[nodiscard]] u16 fget16() { return regs.F.getword(traits::fmask16, traits::ffixed16); }
    void fset16(u16 v) { regs.F.setword(v, traits::fmask16, traits::ffixed16); }
    u32 instruction_tick_scale{1};
    u32 timestamp_tick_divisor{1};
    bool xbox_cpuid{};
    bool apic_present{};
    void (*apic_base_changed)(void *board, u32 previous){};
    void (*guest_exception)(void *board, u8 vector, i32 err, u32 eip, u32 cr2){};
    [[nodiscard]] u32 instruction_ticks(u32 base_cycles) const {
        return base_cycles * instruction_tick_scale;
    }
    u32 timestamp_rate_numerator{};
    u32 timestamp_rate_denominator{1};
    u64 timestamp_epoch_cycles{}, timestamp_epoch_value{};
    [[nodiscard]] u64 timestamp_cycles(u64 ticks) const {
        if (!timestamp_rate_numerator) return ticks / timestamp_tick_divisor;
        const u64 delta = ticks - timestamp_epoch_cycles;
        const u64 quotient = delta / timestamp_rate_denominator;
        const u64 remainder = delta % timestamp_rate_denominator;
        return timestamp_epoch_value + quotient * timestamp_rate_numerator +
            remainder * timestamp_rate_numerator / timestamp_rate_denominator;
    }

    void set_timestamp_rate(u32 denominator) {
        assert(timestamp_rate_numerator && denominator);
        if (denominator == timestamp_rate_denominator) return;
        const u64 now = cpu_clock();
        timestamp_epoch_value = timestamp_cycles(now);
        timestamp_epoch_cycles = now;
        timestamp_rate_denominator = denominator;
    }
#if (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG) || (defined(XBOX_BOOT_DIAG) && XBOX_BOOT_DIAG)
    [[nodiscard]] u32 diagnostic_instruction_eip() const {
        return executing_cell ? decoded_cell_eip(*executing_cell) : d.start_IP;
    }

    [[nodiscard]] u64 diagnostic_instruction_ticks() const {
        return ci_instruction_cycles(executing_cell);
    }
#endif
    u64 cycles{};
    u64 *ci_clock_source{};
    u64 ci_clock_bias{};
    u32 ci_call_out_prefix{};
    [[nodiscard]] u64 cpu_clock() const {
        if constexpr (traits::timing_p5 || traits::timing_p6)
            if (ci_clock_source) return *ci_clock_source + ci_clock_bias;
        return cycles;
    }

    void begin_ci_clock(u64 *source) {
        if constexpr (traits::timing_p5 || traits::timing_p6) {
            if (!source || ci_clock_source) return;
            ci_clock_bias = cycles - *source;
            ci_clock_source = source;
        }
    }

    void end_ci_clock() {
        if constexpr (traits::timing_p5 || traits::timing_p6) {
            if (!ci_clock_source) return;
            cycles = *ci_clock_source + ci_clock_bias - ci_call_out_prefix;
            ci_call_out_prefix = 0;
            ci_clock_source = nullptr;
        }
    }

    void charge_bus_wait(u64 ticks) {
        if (!ticks) return;
        if (rep_master_cycles) *rep_master_cycles += ticks;
        else standalone_bus_wait += ticks;
        if (native_executing || !ci_clock_source) cycles += ticks;
    }

    void charge_instruction_extra(u32 clocks) {
        if constexpr (traits::timing_p5 || traits::timing_p6)
            charge_bus_wait(instruction_ticks(clocks));
    }

    [[nodiscard]] u32 take_standalone_bus_wait(u32 fixed) {
        assert(standalone_bus_wait <= UINT32_MAX - fixed);
        const u32 total = fixed + static_cast<u32>(standalone_bus_wait);
        standalone_bus_wait = 0;
        return total;
    }

    // Pentium/P6 TSC continues through HLT, Intel SDM vol.3B, 19.17.
    void idle_until(u64 *master_cycles, u64 deadline) {
        assert(!ci_clock_source);
        if (*master_cycles < deadline) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (block_hotness_profile) block_profile_idle_cycles += deadline - *master_cycles;
#endif
            idle_ticks += deadline - *master_cycles;
            cycles += deadline - *master_cycles;
            *master_cycles = deadline;
        }
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    bool count_ctrans{};
    bool trace_ctrans_frames{};
    bool native_frame_coverage{};
    u64 ctrans_op[256]{}, ctrans_op0f[256]{};
    u64 ctrans_total{}, ctrans_ccall_total{}, ctrans_generic_total{};
    u64 ctrans_native_blocks_total{}, ctrans_native_cells_total{};
    u64 ctrans_ci_blocks_total{}, ctrans_ci_cells_total{};
    u64 ctrans_native_x87_total{}, ctrans_ci_x87_total{};
    u64 ctrans_chain_guard_no_host_mmu{}, ctrans_chain_guard_required_mask{};
    struct ctrans_frame_sample {
        u64 ccall{}, generic{}, native_blocks{}, native_cells{}, ci_blocks{}, ci_cells{};
        u64 native_x87{}, ci_x87{};
    };
    ctrans_frame_sample ctrans_frame_base{};
    u64 ctrans_frame_seq{};
    std::vector<ctrans_frame_sample> ctrans_frames{};
#endif
    std::atomic<bool> ctrans_reset_pending{};
#if defined(PC_CODE_WRITE_PROFILE)
    struct code_write_frame_sample {
        u64 touches{}, bytes{}, unique_pages{}, span_hits{}, offspan{}, version_bumps{};
        u64 unique_bumped_pages{};
    } code_write_frame_current{};
    std::vector<code_write_frame_sample> code_write_frames{};
    std::unique_ptr<u32[]> code_write_frame_stamp{};
    std::unique_ptr<u32[]> code_write_bump_frame_stamp{};
    u32 code_write_frame_epoch{1};
    size_t code_write_profile_split{};
    bool code_write_profile_split_valid{};
    [[gnu::always_inline]] void profile_code_write_touch(u32 physical, u32 size) {
        code_write_frame_current.touches++;
        code_write_frame_current.bytes += size;
        if (!code_write_frame_stamp) return;
        u32 &stamp = code_write_frame_stamp[physical >> 12];
        if (stamp == code_write_frame_epoch) return;
        stamp = code_write_frame_epoch;
        code_write_frame_current.unique_pages++;
    }

    [[gnu::always_inline]] void profile_code_write_bump_page(u32 physical) {
        if (!code_write_bump_frame_stamp) return;
        u32 &stamp = code_write_bump_frame_stamp[physical >> 12];
        if (stamp == code_write_frame_epoch) return;
        stamp = code_write_frame_epoch;
        code_write_frame_current.unique_bumped_pages++;
    }

    void sample_code_write_frame() {
        code_write_frames.push_back(code_write_frame_current);
        code_write_frame_current = {};
        if (++code_write_frame_epoch == 0) {
            if (code_write_frame_stamp)
                std::fill_n(code_write_frame_stamp.get(), size_t{1} << 20, 0u);
            if (code_write_bump_frame_stamp)
                std::fill_n(code_write_bump_frame_stamp.get(), size_t{1} << 20, 0u);
            code_write_frame_epoch = 1;
        }
    }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    void note_ctrans(u8 op, u8 op2, bool generic) {
        ctrans_total++;
        if (generic) ctrans_generic_total++;
        else ctrans_ccall_total++;
        ctrans_op[op]++;
        if (op == 0x0F) ctrans_op0f[op2]++;
    }

    void note_ctrans_ci_block() {
#if defined(X86_SLOW_PROFILE)
        slow_ci_pending = true;
#endif
        if (count_ctrans || native_frame_coverage) [[unlikely]] ctrans_ci_blocks_total++;

    }
#endif

#if defined(X86_SLOW_PROFILE)
    std::unique_ptr<slow_profile> slow_census;
    u64 *slow_counts{};
    bool slow_ci_pending{};
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    void note_ctrans_ci_cell(u8 opcode) {
        if (count_ctrans || native_frame_coverage) [[unlikely]] {
            ctrans_ci_cells_total++;
            if (opcode >= 0xD8 && opcode <= 0xDF) ctrans_ci_x87_total++;
        }

    }
#endif

    void reset_ctrans() { ctrans_reset_pending.store(true, std::memory_order_release); }
    void begin_ctrans_frame() {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        native_begin_compile_frame();
#endif
        native_sample_sse_mode();
        if (execution_options.tiered_compilation) native_service_compilation();
        if (!ctrans_reset_pending.exchange(false, std::memory_order_acq_rel)) return;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile_segmented && ci_profile) ci_profile->reset();

        if (block_current_profile_segmented && block_current_profile)
            block_current_profile->reset();

#endif
#if defined(PC_CODE_WRITE_PROFILE)
        code_write_profile_split = code_write_frames.size();
        code_write_profile_split_valid = true;
#endif
        native_reset_measurement_segment();
#if defined(PC_CI_RUNTIME_PROFILES)
        if (!count_ctrans && !native_frame_coverage) return;

        for (u32 i = 0; i < 256; i++) { ctrans_op[i] = 0; ctrans_op0f[i] = 0; }
        ctrans_total = ctrans_ccall_total = ctrans_generic_total = 0;
        ctrans_native_blocks_total = ctrans_native_cells_total = 0;
        ctrans_ci_blocks_total = ctrans_ci_cells_total = 0;
        ctrans_native_x87_total = ctrans_ci_x87_total = 0;
        ctrans_chain_guard_no_host_mmu = ctrans_chain_guard_required_mask = 0;
        ctrans_frame_base = {};
        ctrans_frame_seq = 0;
        ctrans_frames.clear();
#endif

    }
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_CI_NATIVE_CCALL_PROFILE) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    void sample_ctrans_frame() {
#if defined(X86_SLOW_PROFILE)
        if (slow_census) slow_census->finish_frame();
#endif
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_CI_NATIVE_CCALL_PROFILE) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        native_sample_compile_frame();
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        native_sample_admission_frame();
        if (!count_ctrans && !native_frame_coverage) return;

        const ctrans_frame_sample now{
            ctrans_ccall_total, ctrans_generic_total,
            ctrans_native_blocks_total, ctrans_native_cells_total,
            ctrans_ci_blocks_total, ctrans_ci_cells_total,
            ctrans_native_x87_total, ctrans_ci_x87_total};
        const ctrans_frame_sample sample{
            now.ccall - ctrans_frame_base.ccall,
            now.generic - ctrans_frame_base.generic,
            now.native_blocks - ctrans_frame_base.native_blocks,
            now.native_cells - ctrans_frame_base.native_cells,
            now.ci_blocks - ctrans_frame_base.ci_blocks,
            now.ci_cells - ctrans_frame_base.ci_cells,
            now.native_x87 - ctrans_frame_base.native_x87,
            now.ci_x87 - ctrans_frame_base.ci_x87};
        ctrans_frame_base = now;
        ctrans_frames.push_back(sample);
        ctrans_frame_seq++;
        if (trace_ctrans_frames)
            fprintf(stderr,
                    "[ctrans-frame] frame=%llu compiled-C-calls=%llu generic=%llu "
                    "native-blocks=%llu native-cells=%llu CI-blocks=%llu CI-cells=%llu "
                    "native-x87=%llu CI-x87=%llu\n",
                    static_cast<unsigned long long>(ctrans_frame_seq),
                    static_cast<unsigned long long>(sample.ccall),
                    static_cast<unsigned long long>(sample.generic),
                    static_cast<unsigned long long>(sample.native_blocks),
                    static_cast<unsigned long long>(sample.native_cells),
                    static_cast<unsigned long long>(sample.ci_blocks),
                    static_cast<unsigned long long>(sample.ci_cells),
                    static_cast<unsigned long long>(sample.native_x87),
                    static_cast<unsigned long long>(sample.ci_x87));
#endif

    }
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    std::vector<ad_write> *ad_fifo{};
    void record_ad_write(u32 a, u8 v) {
        if (ad_fifo) [[unlikely]]
            ad_fifo->push_back({a, v, regs.EIP, ci_instruction_cycles(executing_cell)});
    }
#else
    void record_ad_write(u32, u8) {}
#endif
    std::vector<irq_event> *irq_record{};
    const std::vector<irq_event> *irq_replay{};
    size_t irq_replay_pos{};
    u64 irq_replay_mismatch{};
    u8 irq_replay_bad_got{}, irq_replay_bad_expected{};
    u64 *lockstep_master_cycles{};
    bool irq_replaying() const { return irq_replay != nullptr; }
    u64 replay_next_cyc() const {
        return (irq_replay && irq_replay_pos < irq_replay->size()) ? (*irq_replay)[irq_replay_pos].cyc
                                                                   : ~0ull;
    }
    std::vector<io_event> *io_record{};
    const std::vector<io_event> *io_replay{};
    size_t io_replay_pos{};
    u64 io_mismatch{};
    bool io_underrun{};
    bool rep_dbg_log{};
    char rep_dbg_side{'?'};
    bool io_bad_seen{}; u16 io_bad_port{}; u8 io_bad_size{}; bool io_bad_write{};
    u32 io_bad_got{}; u32 io_bad_exp_val{}; u16 io_bad_exp_port{}; u32 io_bad_pos{};
    u32 io_replay_take(u16 port, u8 size, bool write, u32 wval) {
        if (io_replay_pos >= io_replay->size()) [[unlikely]] { io_underrun = true; io_mismatch++; return 0; }
        const u32 pos = static_cast<u32>(io_replay_pos);
        const io_event &e = (*io_replay)[io_replay_pos++];
        if (e.port != port || e.size != size || e.write != write || e.value != wval) [[unlikely]] {
            io_mismatch++;
            if (!io_bad_seen) {
                io_bad_seen = true; io_bad_pos = pos;
                io_bad_port = port; io_bad_size = size; io_bad_write = write; io_bad_got = wval;
                io_bad_exp_port = e.port; io_bad_exp_val = e.value;
            }
        }
        return e.value;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    std::unique_ptr<ci_profile_state> ci_profile{};
    std::unique_ptr<block_current_profile_state> block_current_profile{};
    std::unique_ptr<tlb_profile_state> tlb_profile{};
    std::unique_ptr<flag_profile_state> flag_profile{};
    bool ci_profile_segmented{};
    bool block_current_profile_segmented{};
#endif
    std::unique_ptr<tlb_entry[]> tlb{};
    bool shutdown{}; // fault during fault delivery, double fault path: CPU shutdown
    bool virtual_block_active{};
    u8 last_exception_type{};

    u8 intr_vector{};

    [[nodiscard]] u32 cs_base() const { return segd[SEG_CS].base; }
#if defined(PC_CI_RUNTIME_PROFILES)
    [[nodiscard]] bool ci_profile_enabled() const { return ci_profile != nullptr; }
    [[nodiscard]] u64 ci_profile_retired() const {
        return ci_profile ? ci_profile->retired : 0;
    }

    [[nodiscard]] u64 ci_profile_block_entries() const {
        return ci_profile ? ci_profile->block_entries : 0;
    }

    [[nodiscard]] u64 ci_profile_mode_retired(u32 mode) const {
        return ci_profile && mode < 4 ? ci_profile->mode_retired[mode] : 0;
    }

#endif
    [[nodiscard]] u32 diagnostic_mode_flags() const {
        const bool pe = traits::isa286 && (regs.CR0 & 1u);
        const bool pg = traits::isa386 && (regs.CR0 & 0x80000000u);
        const bool vm = traits::isa386 && regs.F.VM;
        const bool cs32 = traits::isa386 && segd[SEG_CS].db;
        return static_cast<u32>(pe) | (static_cast<u32>(pg) << 1) |
               (static_cast<u32>(vm) << 2) | (static_cast<u32>(cs32) << 3) |
               (static_cast<u32>(cpl() & 3u) << 4);
    }
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
    [[gnu::always_inline]] void note_ci_profile_retire(u8 primary, u8 secondary) {
#if defined(PC_MEMORY_TIMING)
        if (memory_observer) memory_observer->fetch_unretired = false;
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        if (!ci_profile) return;

        ci_profile->retired++;
        const u32 mode = traits::isa386 && regs.F.VM
                             ? 3u
                             : !(traits::isa286 && (regs.CR0 & 1u))
                                   ? 0u
                                   : traits::isa386 && (regs.CR0 & 0x80000000u) ? 2u : 1u;
        ci_profile->mode_retired[mode]++;
        ci_profile->note_opcode(primary, secondary);
#endif

    }
#if defined(PC_CI_RUNTIME_PROFILES)
    void add_ci_profile_host_ns(u64 ns) { if (ci_profile) ci_profile->host_ns += ns; }

#endif
#endif
    u32 (*resolve_physical)(void *, u32){};
    void *resolve_physical_context{};
    [[nodiscard]] u32 backing_physical(u32 physical) const {
        return resolve_physical ? resolve_physical(resolve_physical_context, physical) : physical;
    }

    void physical_decode_changed() {
        flush_tlb(true);
        invalidate_stack_cache();
        d.fetch_phys_valid = false;
        virtual_end() = true;
    }

    void code_was_written(u32 physical, u32 size) { note_code_write(physical, size); }
    u32 device_servicing{};
    void device_code_was_written(u32 physical, u32 size) {
        if (!code_page_version || !size) return;
        const u32 first = physical >> 12, last = (physical + size - 1) >> 12;
        for (u32 page = first; page <= last; page++) {
            const u32 lo = page == first ? physical : page << 12;
            const u32 hi = page == last ? physical + size : (page + 1) << 12;
            bump_code_page_span<false>(lo, hi - lo);
        }
    }

    void invalidate_stack_cache() {
        stack_cache_linear_page = 0xFFFF'FFFFu;
        stack_cache_read_page = nullptr;
        stack_cache_write_page = nullptr;
    }

    void set_fast_ram(u8 *ptr, u32 limit) {
        const bool changed =
            fast_ram != ptr || fast_ram_no_debug_limit != limit;
        fast_ram = ptr;
        fast_ram_limit = fast_ram_no_debug_limit = limit;
        if (changed) {
            invalidate_tlb_host_pages();
            invalidate_fetch_a_cache();
        }
    }

    void set_fast_ram_hole(u32 begin, u32 end) {
        if (fast_ram_hole_begin == begin && fast_ram_hole_end == end) return;
        fast_ram_hole_begin = begin;
        fast_ram_hole_end = end;
        invalidate_tlb_host_pages();
        invalidate_fetch_a_cache();
    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    void pause_ctrans_frame() { native_pause_compile_frame(); }
#endif
    void set_software_mmu_enabled(bool enabled) { software_mmu_enabled = enabled; }
    [[nodiscard]] bool software_mmu_is_enabled() const { return software_mmu_enabled; }
#if defined(PC_CI_RUNTIME_PROFILES)
    void dump_ci_profile() const;
    void dump_block_current_profile() const;
    void dump_tlb_profile() const;
#endif
#if defined(PC_FETCH_A_PROFILE)
    void dump_fetch_a_profile() const;
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    void dump_block_hotness_profile();
    [[nodiscard]] block_onehit_guest_snapshot block_onehit_snapshot() const;
    void dump_block_onehit_guest_cycles() const;
    void close_block_onehit_fault(u64 projected_master);
#endif
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_CI_NATIVE_CCALL_PROFILE) || defined(PC_CODE_WRITE_PROFILE)
    void dump_native_stats();
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    void enable_flag_profile() { flag_profile = std::make_unique<flag_profile_state>(); }
    void dump_flag_profile() const;
#endif
    [[nodiscard]] bool peek_translate(u32 lin, u32 &phys_out) const {
        if (!traits::isa386 || !(regs.CR0 & 0x80000000u)) { phys_out = backing_physical(lin); return true; }
        const u32 pde_a = backing_physical((regs.CR3 & 0xFFFFF000u) + ((lin >> 22) << 2));
        const u32 pde = peek_phys32(pde_a);
        if (!(pde & 1)) return false;
        if (large_page(pde)) {
            if (large_page_reserved(pde)) return false;
            phys_out = backing_physical(large_page_base(lin, pde)) | (lin & 0xfff);
            return true;
        }
        const u32 pte_a = backing_physical((pde & 0xFFFFF000u) + (((lin >> 12) & 0x3FFu) << 2));
        const u32 pte = peek_phys32(pte_a);
        if (!(pte & 1)) return false;
        phys_out = backing_physical(pte & 0xFFFFF000u) | (lin & 0xFFFu);
        return true;
    }

    [[nodiscard]] el1_read_walk_result el1_prepare_read_page(u32 lin) {
        el1_read_walk_result out{};
        const bool paging = traits::isa386 && (regs.CR0 & 0x80000000u);
        const bool user = effective_access_cpl() == 3;
        if (!paging) {
            out.physical_page = backing_physical(lin & 0xFFFFF000u);
            out.mapped = true;
            return out;
        }
        const u32 pde_a = backing_physical((regs.CR3 & 0xFFFFF000u) + ((lin >> 22) << 2));
        const u32 pde = rd_phys32(pde_a);
        if (!(pde & 1)) { out.fault_error = user ? 4u : 0u; return out; }
        const bool large = large_page(pde);
        if (large && large_page_reserved(pde)) { out.fault_error = 9u | (user ? 4u : 0u); return out; }
        const u32 pte_a = backing_physical(large ? pde_a : (pde & 0xFFFFF000u) + (((lin >> 12) & 0x3FFu) << 2));
        const u32 pte = large ? pde : rd_phys32(pte_a);
        if (!(pte & 1)) { out.fault_error = user ? 4u : 0u; return out; }
        const bool page_user = (pde & 4) && (pte & 4);
        if (user && !page_user) { out.fault_error = 1u | 4u; return out; }
        if (!(pde & 0x20)) wr_phys8(pde_a, static_cast<u8>(pde | 0x20));
        if (!large && !(pte & 0x20)) wr_phys8(pte_a, static_cast<u8>(pte | 0x20));

        tlb_entry &cached = tlb[(lin >> 12) & 2047];
        cached.tag = (lin >> 12) + 1;
        cached.user_tag = page_user ? cached.tag : 0;
        cached.physical_page = backing_physical(large ? large_page_base(lin, pde) : pte & 0xFFFFF000u);
        cached.pte_address = pte_a;
        cached.permissions = static_cast<u8>((page_user ? 1 : 0) | ((pde & pte & 2) ? 2 : 0) |
                                             ((pte & 0x40) ? 4 : 0));
        cached.host_page = software_mmu_enabled ? ram_at(cached.physical_page, 0x1000) : nullptr;
        out.physical_page = cached.physical_page;
        out.mapped = true;
        return out;
    }

    [[noreturn]] void el1_reflect_page_fault(u32 linear, u32 error) {
        pf(linear, (error & 2) != 0, (error & 4) != 0, error & 9);
    }
    void *bus_ptr{};
    x86_read8_t read8{};
    x86_read16_t read16{};
    x86_read32_t read32{};
    x86_write8_t write8{};
    x86_write16_t write16{};
    x86_write32_t write32{};
    x86_bus_access bus_access[2]{};
    u8 *fast_ram{};
    u32 fast_ram_limit{};
    u32 fast_ram_no_debug_limit{};
    // Not DRAM: a PC's 640K-1MB adapter, BIOS and VGA space.
    u32 fast_ram_hole_begin{0xA0000u}, fast_ram_hole_end{0x100000u};
    const u32 *pending_ram_begin{}, *pending_ram_end{};
    const std::vector<u64> *pending_ram_pages{};
    void set_pending_ram(const u32 *begin, const u32 *end, const std::vector<u64> *pages) {
        pending_ram_begin = begin; pending_ram_end = end; pending_ram_pages = pages;
    }

    void pending_ram_changed() { invalidate_tlb_host_pages(); }
    [[nodiscard]] bool pending_ram(u32 p, u32 n) const {
        if (!pending_ram_end || p >= *pending_ram_end || p + n <= *pending_ram_begin) return false;
        const auto &pages = *pending_ram_pages;
        if (pages.empty()) return true;
        const u32 last = std::min<u32>((std::min(p + n, *pending_ram_end) - 1) >> 12, static_cast<u32>(pages.size() * 64 - 1));
        for (u32 page = std::max(p, *pending_ram_begin) >> 12; page <= last; ++page)
            if ((pages[page >> 6] >> (page & 63)) & 1) return true;
        return false;
    }
    u8 *host_mmu_window{};
    u8 *host_mmu_write_window{};
    u8 *host_mmu_para_window{};
    bool host_mmu_para_zero{};
    u32 host_mmu_para_index{~0u};
    x86_host_mmu_flush_t host_mmu_reproject{};
#if defined(PC_CI_SUPERVISOR_WINDOWS)
    u8 *host_mmu_user_window{};
    u64 host_mmu_projection_span{};
#endif
    bool host_mmu_write_load_proves_write{};
    u32 *host_mmu_physical_page{};
    u8 *host_mmu_mapping_flags{};
    u32 *host_mmu_pte_address{};
    u8 *host_mmu_permissions{};
    const u16 *host_mmu_table_refs{};
    const u8 *host_mmu_fetch_a{};
    u32 host_mmu_context_token{};
    x86_host_mmu_flush_t host_mmu_flush{};
    x86_host_mmu_flush_t host_mmu_flush_all{};
    x86_host_mmu_invalidate_t host_mmu_invalidate{};
    bool (*host_mmu_invalidate_page)(void *, u32 linear, u32 directory){};
    x86_host_mmu_internal_write_t host_mmu_internal_write{};
    x86_host_mmu_code_page_t host_mmu_code_page{};
    x86_host_mmu_track_page_table_t host_mmu_track_page_table{};
    x86_host_mmu_map_t host_mmu_map{};
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    void *native_host_dispatch_aperture{};
    void *native_host_dispatch_context_aperture{};
    void *native_host_dispatch_fallback{};
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    void *native_host_dispatch_landing_context{};
    void *native_host_dispatch_resolver{};
    void *native_host_dispatch_dynamic_boundary{};
    void *native_host_dispatch_forced_boundary{};
    void *native_host_dispatch_owner_handoff{};
    void *native_host_dispatch_guard_handoff{};
    void *native_host_dispatch_validation_handoff{};
    void *native_host_dispatch_validation_many_handoff{};
    void *native_host_dispatch_validation_region_handoff{};
    uintptr_t native_validation_load_pc[10]{};
    void *native_validation_fault_handoff{};
    [[nodiscard]] bool native_is_validation_load(u64 pc) const {
        return pc && std::find(std::begin(native_validation_load_pc),
                               std::end(native_validation_load_pc), pc) !=
                     std::end(native_validation_load_pc);
    }
    void *native_host_dispatch_slow_aperture{};
    [[nodiscard]] bool native_host_dispatch_prefix_owner_is_direct(
        u32 eip, bool require_native_body = false) const;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    [[nodiscard]] bool native_test_promotion_owner_index();
    [[nodiscard]] u32 native_test_deferred_upgrade_bind();
#endif
#if defined(__aarch64__)
    [[nodiscard]] bool native_test_validation_landing_growth();
    [[nodiscard]] bool native_test_reconstruction_marker_clones();
    [[nodiscard]] bool native_test_baseline_owner_publication();
    [[nodiscard]] bool native_test_baseline_register_templates();
#endif
#endif
    x86_host_dispatch_publish_t host_dispatch_publish{};
    x86_host_dispatch_invalidate_t host_dispatch_invalidate{};
    x86_host_dispatch_code_write_t host_dispatch_code_write{};
    x86_host_dispatch_invalidate_bank_t host_dispatch_invalidate_bank{};
    x86_host_dispatch_invalidate_all_t host_dispatch_invalidate_all{};
    x86_host_dispatch_reset_t host_dispatch_reset{};
    u64 native_host_dispatch_state_key{~0ull};
    u8 native_host_dispatch_mode{};
    u8 native_host_dispatch_active_bank{};
    bool native_host_dispatch_user_key_valid{};
#if defined(PC_CI_SUPERVISOR_WINDOWS)
    bool native_host_dispatch_kernel_hot{true};
#else
    bool native_host_dispatch_kernel_hot{};
#endif
    bool native_host_dispatch_segmented_hot{};
    u32 native_cs_limit_pin{0xFFFF'FFFFu};
    u8 native_cs_pin_generation{};
    bool native_cs_limit_pin_enabled{};
    bool native_cs_limit_pin_hot{};
    [[nodiscard]] bool native_cs_pin_shape() const {
        const auto &cs = segd[SEG_CS];
        return (regs.CR0 & 1u) && !regs.F.VM && cs.valid && cs.base == 0 && !cs.ed && cs.db &&
               cs.limit != 0xFFFF'FFFFu;
    }

    [[nodiscard]] u64 native_cs_pin_bit() const {
        return native_cs_limit_pin_enabled && native_cs_pin_generation < 3 && native_cs_pin_shape() &&
               segd[SEG_CS].limit >= native_cs_limit_pin ? NSM_CS_PIN0 << native_cs_pin_generation : 0;
    }

    [[nodiscard]] bool native_cs_pinned() const { return native_cs_pin_bit() != 0; }
    [[nodiscard]] bool native_cs_pinned_hot() const {
        return native_cs_limit_pin_hot && native_cs_pinned();
    }
    u64 native_host_dispatch_key_changes{};
    u64 native_host_dispatch_changed_bits{};
    u64 native_host_dispatch_state_invalidates{};
    u64 native_host_dispatch_seen_key[NATIVE_HOST_DISPATCH_BANK_CAPACITY]{};
    u64 native_host_dispatch_seen_count[NATIVE_HOST_DISPATCH_BANK_CAPACITY]{};
    u8 native_host_dispatch_seen_mode[NATIVE_HOST_DISPATCH_BANK_CAPACITY]{};
    u8 native_host_dispatch_seen_keys{};
    static constexpr u64 NATIVE_HOST_DISPATCH_REKEY_IDLE = 1ull << 18;
    static constexpr u32 NATIVE_HOST_DISPATCH_REKEY_DEMAND = 1024;
    u64 native_host_dispatch_contender_key{~0ull};
    u64 native_host_dispatch_contender_victim_tick{};
    u32 native_host_dispatch_contender_refusals{};
    u64 native_host_dispatch_bank_tick[NATIVE_HOST_DISPATCH_BANK_CAPACITY]{};
    u64 native_host_dispatch_tick_clock{};
    u64 native_host_dispatch_rekeys{};
#endif
    x86_in8_t in8{};
    x86_out8_t out8{};
    x86_in16_t in16{};
    x86_out16_t out16{};
    x86_in32_t in32{};
    x86_out32_t out32{};
    x86_intr_ack_t intr_ack{}; // INTA cycle: fetch vector from the interrupt controller
    x86_block_boundary_t block_boundary{};
    x86_block_boundary_t interrupt_boundary{};
    x86_ferr_t ferr{}; // FERR# output: unmasked FPU error when it is not taken as #MF
    template<bool do_debug>
    void select_bus_access() {
        const x86_bus_access &normal = bus_access[0];
        const x86_bus_access &selected = bus_access[do_debug ? 1 : 0];
        read8 = selected.read8 ? selected.read8 : normal.read8;
        read16 = selected.read16 ? selected.read16 : normal.read16;
        read32 = selected.read32 ? selected.read32 : normal.read32;
        write8 = selected.write8 ? selected.write8 : normal.write8;
        write16 = selected.write16 ? selected.write16 : normal.write16;
        write32 = selected.write32 ? selected.write32 : normal.write32;
        in8 = selected.in8 ? selected.in8 : normal.in8;
        in16 = selected.in16 ? selected.in16 : normal.in16;
        in32 = selected.in32 ? selected.in32 : normal.in32;
        out8 = selected.out8 ? selected.out8 : normal.out8;
        out16 = selected.out16 ? selected.out16 : normal.out16;
        out32 = selected.out32 ? selected.out32 : normal.out32;
        const u32 new_fast_ram_limit = do_debug ? 0 : fast_ram_no_debug_limit;
        if (fast_ram_limit != new_fast_ram_limit) {
            fast_ram_limit = new_fast_ram_limit;
            invalidate_tlb_host_pages();
        }
    }

    template<typename Access, typename... Args>
    [[gnu::always_inline]] auto call_out(Access access, Args... args) {
        const u32 published = publish_call_out_clock(executing_cell);
        if constexpr (std::is_void_v<decltype(access(bus_ptr, args...))>) {
            access(bus_ptr, args...);
            retract_call_out_clock(published);
        } else {
            const auto value = access(bus_ptr, args...);
            retract_call_out_clock(published);
            return value;
        }
    }

    [[nodiscard]] u16 phys_r16(u32 addr) {
        if (read16) return call_out(read16, addr);
        const u8 lo = call_out(read8, addr);
        const u8 hi = call_out(read8, addr + 1);
        return lo | (static_cast<u16>(hi) << 8);
    }

    [[nodiscard]] u32 phys_r32(u32 addr) {
        if (read32) return call_out(read32, addr);
        const u16 lo = phys_r16(addr);
        const u16 hi = phys_r16(addr + 2);
        return lo | (static_cast<u32>(hi) << 16);
    }

    void phys_w16(u32 addr, u16 val) {
        note_code_write(addr, 2);
        if (write16) { call_out(write16, addr, val); return; }
        call_out(write8, addr, val & 0xFF);
        call_out(write8, addr + 1, val >> 8);
    }

    void phys_w32(u32 addr, u32 val) {
        note_code_write(addr, 4);
        if (write32) { call_out(write32, addr, val); return; }
        phys_w16(addr, val & 0xFFFF);
        phys_w16(addr + 2, val >> 16);
    }

    [[nodiscard]] u16 raw_in16(u16 port) {
        if (in16) return in16(bus_ptr, port);
        const u8 lo = in8(bus_ptr, port);
        const u8 hi = in8(bus_ptr, port + 1);
        return lo | (static_cast<u16>(hi) << 8);
    }

    void raw_out16(u16 port, u16 val) {
        if (out16) { out16(bus_ptr, port, val); return; }
        out8(bus_ptr, port, val & 0xFF);
        out8(bus_ptr, port + 1, val >> 8);
    }

    [[nodiscard]] u32 raw_in32(u16 port) {
        if (in32) return in32(bus_ptr, port);
        const u16 lo = raw_in16(port);
        const u16 hi = raw_in16(port + 2);
        return lo | (static_cast<u32>(hi) << 16);
    }

    [[nodiscard]] u8 io_r8(u16 port) {
#if defined(PC_MEMORY_TIMING)
        if (memory_observer && memory_observer->active)
            memory_observer->port(false, port, 1, regs.CR3);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (io_replay) [[unlikely]] {
            const u8 value = in8(bus_ptr, port);
            (void)io_replay_take(port, 1, false, value);
            return value;
        }
        u8 v = in8(bus_ptr, port);
        if (io_record) [[unlikely]] io_record->push_back({port, 1, false, v});
        return v;
#else
        return in8(bus_ptr, port);
#endif
    }

    void io_w8(u16 port, u8 val) {
#if defined(PC_MEMORY_TIMING)
        if (memory_observer && memory_observer->active)
            memory_observer->port(true, port, 1, regs.CR3);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (io_replay) [[unlikely]] io_replay_take(port, 1, true, val);
        else if (io_record) [[unlikely]] io_record->push_back({port, 1, true, val});
#endif
        out8(bus_ptr, port, val);
    }

    [[nodiscard]] u16 io_r16(u16 port) {
#if defined(PC_MEMORY_TIMING)
        if (memory_observer && memory_observer->active)
            memory_observer->port(false, port, 2, regs.CR3);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (io_replay) [[unlikely]] {
            const u16 value = raw_in16(port);
            (void)io_replay_take(port, 2, false, value);
            return value;
        }
        u16 v = raw_in16(port);
        if (io_record) [[unlikely]] io_record->push_back({port, 2, false, v});
        return v;
#else
        return raw_in16(port);
#endif
    }

    void io_w16(u16 port, u16 val) {
#if defined(PC_MEMORY_TIMING)
        if (memory_observer && memory_observer->active)
            memory_observer->port(true, port, 2, regs.CR3);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (io_replay) [[unlikely]] io_replay_take(port, 2, true, val);
        else if (io_record) [[unlikely]] io_record->push_back({port, 2, true, val});
#endif
        raw_out16(port, val);
    }

    [[nodiscard]] u32 io_r32(u16 port) {
#if defined(PC_MEMORY_TIMING)
        if (memory_observer && memory_observer->active)
            memory_observer->port(false, port, 4, regs.CR3);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (io_replay) [[unlikely]] {
            const u32 value = raw_in32(port);
            (void)io_replay_take(port, 4, false, value);
            return value;
        }
        const u32 v = raw_in32(port);
        if (io_record) [[unlikely]] io_record->push_back({port, 4, false, v});
        return v;
#else
        return raw_in32(port);
#endif
    }

    void io_w32(u16 port, u32 val) {
#if defined(PC_MEMORY_TIMING)
        if (memory_observer && memory_observer->active)
            memory_observer->port(true, port, 4, regs.CR3);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (io_replay) [[unlikely]] io_replay_take(port, 4, true, val);
        else if (io_record) [[unlikely]] io_record->push_back({port, 4, true, val});
#endif
        if (out32) { out32(bus_ptr, port, val); return; }
        raw_out16(port, val & 0xFFFF);
        raw_out16(port + 2, val >> 16);
    }

#if defined(PC_MEMORY_TIMING)
    std::unique_ptr<memory_timing::observer> memory_observer;
    void (*memory_timing_projection)(memory_timing::projection_pressure &){};
    struct memory_timing_ticket {
        memory_timing::demand access{}, second{};
        u64 generation{};
        u8 parts{}, described{};
        bool nested{}, raw{};
    };
    void configure_memory_timing(const char *path, std::string_view intervals = {});
    bool describe_memory_timing(memory_timing::demand &access) const;
    memory_timing_ticket begin_memory_timing(u32 linear, u32 size, bool write, bool raw_span = false);
    memory_timing_ticket begin_memory_timing_raw(const void *address, u32 size, bool write);
    void end_memory_timing(const memory_timing_ticket &ticket);
    void memory_timing_fetch(u32 linear, u32 size);
    void memory_timing_ad(u32 physical, u8 value);
    void memory_timing_frame(u64 frame, u64 cycles);
    void memory_timing_pressure(bool after_cr3, u64 frame);
    template<typename F>
    [[gnu::noinline]] auto memory_timing_call(u32 linear, u32 size, bool write, F &&operation) {
        const auto ticket = begin_memory_timing(linear, size, write);
        if constexpr (std::is_void_v<decltype(operation())>) {
            operation(); end_memory_timing(ticket);
        } else {
            auto value = operation(); end_memory_timing(ticket); return value;
        }
    }
#endif
private:
    using insfunc = void (*)(core *);
    static_assert(std::is_pointer_v<insfunc>);
    struct decoded_cell;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    std::shared_ptr<cfg_diagnostic::session> compile_diagnostics;
    native_memory_watch_config native_memory_watch_options{};
    staged_stack_watch_config staged_stack_watch_options{};
    u32 staged_stack_watch_records{};
    void note_staged_stack_write(const u32 *physical, u64 value, u32 size);
    ci_watch_config ci_watch_options{};
    bool ci_watch_active{};
    bool ci_watch_physical_initialized{}, ci_watch_physical_available{};
    u8 ci_watch_physical_previous{};
    u32 ci_watch_physical_records{};
    void ci_value_watch(const decoded_cell *cell, u32 instruction_eip,
                        u32 current_cost = UINT32_MAX);
#endif
    struct decoded_cell_build;
    typedef void (*cached_insfunc)(core *, decoded_cell *) X86_PRESERVE_NONE;

    template<insfunc Handler, bool Snapshot = true, bool MinimalCell = false,
             bool PrepareEA = false, insfunc ColdHandler = Handler,
             bool AssumeHostMmu = false, bool Single = false, bool ShadowSuccessor = false,
             bool ForceChecked = false>
    X86_PRESERVE_NONE static void cached_dispatch(core *cpu, decoded_cell *cell);
    template<u8 Opcode, bool Osize32>
    X86_PRESERVE_NONE static void cached_register_transfer(core *cpu, decoded_cell *cell);
    template<u16 Code, bool Osize32, u8 Subop = 0>
    X86_PRESERVE_NONE static void cached_scalar(core *cpu, decoded_cell *cell);
    template<u16 Code, bool Osize32, u8 Subop>
    [[gnu::always_inline]] static void execute_cached_scalar(core *cpu, const decoded_cell &cell);
    template<u16 Code, bool Osize32, u8 Subop, bool Memory, typename ReadRm, typename WriteRm>
    [[gnu::always_inline]] static void execute_cached_operation(
        core *cpu, const decoded_cell &cell, FLAGS_t &flags, ReadRm &&read_rm, WriteRm &&write_rm);
    cached_insfunc resolve_scalar_exec(const decoded_cell_build &cell);
    template<u16 Code, bool Osize32>
    static cached_insfunc resolve_scalar_group(u8 subop);
    cached_insfunc resolve_register_exec(decoded_cell_build &cell);
    cached_insfunc resolve_memory_exec(decoded_cell_build &cell);
    template<u16 Code, bool Osize32, u8 Subop, u8 Guard, bool BaseOnly = false>
    X86_PRESERVE_NONE static void cached_memory(core *cpu, decoded_cell *cell);
    template<u16 Code, bool Osize32, u8 Subop>
    cached_insfunc select_direct_memory(decoded_cell_build &cell);
    template<u16 Code, bool Osize32>
    cached_insfunc resolve_direct_memory_group(decoded_cell_build &cell);
    void prepare_direct_ci_exception(decoded_cell &cell);
    [[nodiscard, gnu::always_inline]] u32 decoded_cell_eip(const decoded_cell &cell) const;
    [[nodiscard]] u64 ci_instruction_cycles(const decoded_cell *cell) const;
    [[nodiscard, gnu::always_inline]] u32 publish_call_out_clock(const decoded_cell *cell) {
        if constexpr (traits::timing_p5 || traits::timing_p6) {
            if (!cell || native_executing || !cached_chain_active || !ci_clock_source) return 0;
            const u32 prefix = cached_block_cycles_before(cell);
            ci_clock_bias += prefix;
            ci_call_out_prefix = prefix;
            return prefix;
        }
        return 0;
    }

    [[gnu::always_inline]] void retract_call_out_clock(u32 published) {
        if (published) {
            ci_clock_bias -= published;
            ci_call_out_prefix = 0;
        }
    }
    [[gnu::always_inline]] bool direct_ci_raw_eligible(const decoded_cell &cell,
                                                      u32 seg, bool write) const;
    [[gnu::noinline]] bool finish_direct_ci_memory(decoded_cell &cell, bool prepared,
                                                  bool advance = true,
                                                  bool already_profiled = false);
    [[nodiscard]] bool can_install_ci_source_store_successor(const decoded_cell *writer) const;
    [[nodiscard]] bool install_ci_source_store_successor(decoded_cell *writer);
    void restore_ci_source_store_successor();
    template<typename T, u8 Guard, bool Stack, bool Staged, u32 FixedCycles = 0>
    [[gnu::always_inline]] T direct_cell_read(decoded_cell &cell, u32 seg, u32 off, bool &prepared);
    template<typename T, u8 Guard, bool Stack, u32 FixedCycles = 0>
    [[gnu::always_inline]] void direct_cell_write(decoded_cell &cell, u32 seg, u32 off,
                                                 T value, bool &prepared);
    template<u8 Guard, u32 FixedCycles = 0>
    [[gnu::always_inline]] void direct_cell_probe(decoded_cell &cell, u32 seg, u32 off,
                                                 u32 size, bool write, bool &prepared);
    template<u16 Code, bool Osize32, bool Memory, u8 Subop, u8 Guard>
    X86_PRESERVE_NONE static void cached_control(core *cpu, decoded_cell *cell);
    template<u16 Code, bool Osize32, bool Memory, u8 Subop>
    cached_insfunc select_direct_control(decoded_cell_build &cell);
    cached_insfunc resolve_control_exec(decoded_cell_build &cell);
    template<u16 Code, bool Osize32, bool Memory, u8 Subop, u8 Guard>
    X86_PRESERVE_NONE static void cached_system(core *cpu, decoded_cell *cell);
    template<u16 Code, bool Osize32, bool Memory, u8 Subop>
    cached_insfunc select_direct_system(decoded_cell_build &cell);
    cached_insfunc resolve_system_exec(decoded_cell_build &cell);
    [[gnu::always_inline]] bool direct_ci_descriptor_hit(u16 selector, u8 *bytes);
    [[gnu::always_inline]] void direct_ci_load_segment(decoded_cell &cell, u32 index,
                                                      u16 selector, bool &prepared);
    template<u16 Code, bool Osize32, bool Memory, u8 Subop, u8 Guard>
    X86_PRESERVE_NONE static void cached_segment(core *cpu, decoded_cell *cell);
    template<u16 Code, bool Osize32, bool Memory, u8 Subop>
    cached_insfunc select_direct_segment(decoded_cell_build &cell);
    cached_insfunc resolve_segment_exec(decoded_cell_build &cell);
    template<i32 FixedOsize> struct far_access {
        core *cpu;
        decoded_cell *cell{};
        bool prepared{};
        [[gnu::always_inline]] bool osize32() const;
        [[gnu::always_inline]] u32 return_pc() const;
        [[gnu::always_inline]] void prepare();
        [[gnu::always_inline]] void before_commit(bool nonflat = false);
        [[gnu::always_inline]] void charge(u32 cycles);
        [[gnu::always_inline]] void fault(u32 vector);
        [[gnu::always_inline]] void fault_err(u32 vector, u32 error);
        [[gnu::always_inline]] void descriptor(u16 selector, u8 *bytes);
        [[gnu::always_inline]] void descriptor_checked(u16 selector, u8 *bytes, u8 vector);
        [[gnu::always_inline]] void accessed(u16 selector, const u8 *bytes);
        [[gnu::always_inline]] void accessed(u16 selector, u8 access);
        [[gnu::always_inline]] void task(u16 selector, u8 source, u32 return_pc);
        template<typename T> [[gnu::always_inline]] T pop(const SEGD &ss, u32 &esp);
        template<bool Current = true, typename T>
        [[gnu::always_inline]] void push(const SEGD &ss, u32 &esp, T value);
    };
    template<i32 FixedOsize> [[gnu::always_inline]]
    void far_transfer_body(far_access<FixedOsize> &access, u16 sel, u32 off, bool call, u32 ret);
    template<i32 FixedOsize> [[gnu::always_inline]]
    void ret_far_body(far_access<FixedOsize> &access, u16 imm, bool plain);
    template<i32 FixedOsize> [[gnu::always_inline]]
    void pm_ret_far_body(far_access<FixedOsize> &access, u16 imm);
    template<i32 FixedOsize> [[gnu::always_inline]]
    void iret_body(far_access<FixedOsize> &access);
    void far_service(const decoded_cell &cell, u16 code, u32 target, u16 selector);
    template<u16 Code, bool Osize32, bool Memory, u8 Subop>
    X86_PRESERVE_NONE static void cached_far(core *cpu, decoded_cell *cell);
    cached_insfunc resolve_far_exec(decoded_cell_build &cell);
    template<u8 Code, bool Osize32, bool Asize32, u8 Rep, u8 Guard>
    X86_PRESERVE_NONE static void cached_string(core *cpu, decoded_cell *cell);
    template<u8 Code, bool Osize32, bool Asize32, u8 Rep>
    cached_insfunc select_direct_string(decoded_cell_build &cell);
    template<u8 Code, bool Osize32, bool Asize32>
    cached_insfunc select_direct_string_rep(decoded_cell_build &cell);
    cached_insfunc resolve_string_exec(decoded_cell_build &cell);
    [[gnu::noinline]] bool finish_direct_ci_string(decoded_cell &cell, bool prepared,
                                                  u32 elapsed, bool budget_end, bool repeat);
#if defined(X86_SLOW_PROFILE)
    void note_slow_ci(const decoded_cell *cell);
#endif
    template<insfunc Handler>
    static void ins_cached_generic(core *cpu);
    X86_PRESERVE_NONE static void cached_deferred_fetch(core *cpu, decoded_cell *cell);
    template<bool Resume = false>
    X86_PRESERVE_NONE static void cached_sensitive_entry(core *cpu, decoded_cell *cell);
    X86_PRESERVE_NONE static void cached_native_ci_entry(core *cpu, decoded_cell *cell);
    X86_PRESERVE_NONE static void cached_ci_source_store_successor(core *cpu,
                                                                   decoded_cell *successor);
    void materialize_deferred_fetch(decoded_cell &cell);
    template<bool UnifiedHostDispatch, bool CheckSynchronousExit, bool PublishEip = false>
    X86_PRESERVE_NONE static void cached_block_end(core *cpu,
                                                                        decoded_cell *cell);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    X86_PRESERVE_NONE static void cached_block_resolve_entry(
        core *cpu, decoded_cell *cell);
    template<bool PreferNative, bool CheckCiGuard, bool Region = false, bool Checked = false,
             bool LimitedCs = false>
    X86_PRESERVE_NONE static void cached_block_tier_entry(
        core *cpu, decoded_cell *cell);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    template<bool PreferNative, bool CheckCiGuard, bool Region = false, bool Checked = false,
             bool TrackNative = true, bool LimitedCs = false>
    X86_PRESERVE_NONE static void cached_block_prefix_entry(
        core *cpu, decoded_cell *prefix_cell);
    template<bool PreferNative>
    X86_PRESERVE_NONE static void cached_block_fetch_prefix_entry(
        core *cpu, decoded_cell *prefix_cell);
    X86_PRESERVE_NONE static void cached_block_native_prefix_entry(
        core *cpu, decoded_cell *prefix_cell) requires(hot_slow);
    X86_PRESERVE_NONE static void cached_block_validate_prefix_entry(
        core *cpu, decoded_cell *prefix_cell) requires(hot_slow);
#endif
#endif

    struct decoded_ea {
        i32 displacement{};
        u8 base{0xFF};
        u8 index{0xFF};
        u8 scale : 2 {};
        u8 default_seg : 3 {SEG_DS};
        u8 address32 : 1 {};
        u8 is_reg : 1 {};
        u8 undefined_sib : 1 {};
    };

    struct alignas(16) decoded_cell {
        cached_insfunc exec{};
        decoded_ea ea{};
        // An x86 encoding has at most one explicit ModR/M EA; the only two-immediate forms,
        // ENTER and immediate far CALL/JMP, have no EA.
        u32 immediate0{};
        u16 modeled_cycles{};
        u16 pc_offset{};
        i8 seg_override{-1};
        u8 length{};
        u8 opcode{};
        u8 opcode2{};
        u8 modrm{};
        u8 prefix_cycles{};
        u8 rep{};
        bool osize32 : 1 {};
        bool asize32 : 1 {};
        bool has_lock : 1 {};
        bool deferred_eip : 1 {};
        bool has_ea : 1 {};
        bool has_modrm : 1 {};
        u8 immediate_count : 2 {};
    };
    static_assert(sizeof(decoded_cell) == 32);
#if defined(PC_MEMORY_TIMING)
    [[gnu::always_inline]] static cached_insfunc ci_cell_target(core *cpu, decoded_cell *cell) {
        if (cpu->memory_observer && cpu->memory_observer->active) {
            const auto *block = cpu->active_cached_block;
            const uintptr_t at = reinterpret_cast<uintptr_t>(cell);
            const uintptr_t base = block ? reinterpret_cast<uintptr_t>(block->cells.data()) : 0;
            if (block && at >= base && at - base < block->cells.size() * sizeof(decoded_cell) &&
                block->instruction_slot(u32((at - base) / sizeof(decoded_cell))) && cell->length &&
                cell->exec != &core::cached_ci_source_store_successor)
                cpu->memory_timing_fetch(cpu->phys(SEG_CS, cpu->decoded_cell_eip(*cell)), cell->length);
        }
        return cell->exec;
    }
#endif
    static constexpr u8 decoded_cell_checked_write = 0x80;
    static constexpr u8 decoded_cell_checked_memory = 0x20;
    // This cell is the architecturally protected successor of STI/MOV-SS/POP-SS.
    static constexpr u8 decoded_cell_shadow_successor = 0x40;
    static constexpr u8 decoded_cell_annotations =
        decoded_cell_checked_write | decoded_cell_checked_memory | decoded_cell_shadow_successor;
    [[nodiscard]] static constexpr u8 decoded_prefix_cycles(const decoded_cell &cell) {
        return cell.prefix_cycles & ~decoded_cell_annotations;
    }

    struct decoded_cell_build : decoded_cell {
        u64 ci_required_mask{};
        u8 subop{};
        bool deferred_fetch{};
        bool force_checked{};
        i8 owner_cs_limited{-1};
    };
    struct decoded_region_instruction {
        decoded_cell_build cell;
        std::array<u32, 15> physical_bytes{};
        std::array<u8, 15> code_bytes{};
    };
    struct decoded_region {
        region::graph graph;
        std::vector<decoded_region_instruction> instructions;
        struct cell_site {
            u32 eip{}, local_cycles{}, local_retired{};
            u32 node{region::no_index};
        };
        struct edge_targets {
            decoded_cell *target[2]{};
            u32 taken_eip{};
            u8 checkpoints{}, external{};
        };
        std::vector<cell_site> sites;
        std::vector<edge_targets> edges;
        std::vector<u32> block_cells, node_cells;
        std::vector<region_source_span> sources;
        std::vector<u32> page_offsets;
        region_source_table validation;
        // Code outside the unit that an edge's wait_cost depends on.
        struct wait_byte { u32 pc{}, physical{}; u8 value{}; };
        std::vector<wait_byte> wait_bytes;
    };
    static constexpr u32 decoded_native_hypercall_interior = UINT32_C(1) << 31;
    // 0F FF is the architectural two-byte #UD.
    static constexpr u32 decoded_hypercall_two_byte_ud = UINT32_C(1) << 30;
    static constexpr u32 decoded_native_hypercall_service = UINT32_C(1) << 29;
    static constexpr u32 decoded_native_hypercall_terminal = UINT32_C(1) << 28;

    enum class rm_form : i8 {
        dynamic = -1,
        memory = 0,
        reg = 1,
    };

    struct decoded_block;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    struct host_dispatch_owner {
        decoded_block *owner{};
    };
    struct alignas(16) ci_dispatch_entry {
        cached_insfunc exec{};
        decoded_block *owner{};
    };
    static_assert(offsetof(ci_dispatch_entry, exec) == 0);
    static_assert(sizeof(ci_dispatch_entry) == 2 * sizeof(void *));
    static_assert(alignof(ci_dispatch_entry) >= alignof(decoded_cell));
#endif

    struct decoded_block {
        std::vector<decoded_cell> cells;
        u64 ci_required_mask{};
        void *native{};
        void *native_family{};
        bool native_live{};
        bool native_attach_attempted{};
        bool ci_hot_qualified{};
        decoded_block *link_next{};
        decoded_block *link_alt{};
        u32 start_linear{};
        u32 link_next_linear{};
        u32 link_alt_linear{};
        u32 link_next_physical{};
        u32 link_alt_physical{};
        u32 physical_start{};
        u32 mapping_epoch{};
        u32 link_mapping_epoch{};
        u64 code_hash{};
        u32 page[2]{};
        u32 page_version[2]{};
        u32 hotness{};
        u16 instruction_count{};
        u16 byte_span{};
        u8 page_count{};
        // The last of the pages: code a wait's closing edge followed (decode/wait_calls.inc). The unit fetches no
        // instruction there, so they set no Accessed bit at its entry; the calls' own blocks do.
        u8 wait_page_count{};
        u8 mode{};
        bool direct_linkable{};
        bool valid{};
        bool no_host_mmu{};
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        ci_dispatch_entry ci_dispatch{};
        ci_dispatch_entry jit_dispatch{};
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        void *host_dispatch_ci_landing{};
        void *host_dispatch_guarded_landing{};
        void *host_dispatch_validation_landing{};
        u8 host_dispatch_rearm{};
        host_dispatch_validation_chain host_dispatch_validations;
#endif
#endif
        struct overflow_source {
            u32 physical{}, version{};
        };
        static constexpr u32 max_source_pages = 32;
        struct cold_owner_data {
            std::array<overflow_source, max_source_pages - 2> sources{};
            std::unique_ptr<decoded_region> region;
            std::vector<std::pair<u32, cached_insfunc>> ci_raw_exec;
            struct limited_cs_cell {
                u32 index;
                cached_insfunc generic;
                cached_insfunc direct;
            };
            std::vector<limited_cs_cell> limited_cs_cells;
            bool ci_checked_bound{};
            bool limited_cs_bound{};
            bool limited_cs_eligible{};
            u32 limited_cs_branch_delta{};
            u32 limited_cs_branch_mask{};
        };
        static_assert(offsetof(cold_owner_data, sources) == 0);
        std::unique_ptr<cold_owner_data> extra_sources;
        bool ci_checked_bound() const {
            return extra_sources && extra_sources->ci_checked_bound;
        }

        decoded_region *region_data() const {
            return extra_sources ? extra_sources->region.get() : nullptr;
        }

        const decoded_cell &instruction(u32 ordinal) const {
            assert(ordinal < instruction_count);
            const auto *region = region_data();
            return cells[region ? region->node_cells[ordinal] : ordinal];
        }

        bool instruction_slot(u32 index) const {
            if (const auto *region = region_data())
                return index < region->sites.size() &&
                    region->sites[index].node != region::no_index;
            return index < instruction_count && cells.size() == static_cast<size_t>(instruction_count) + 1;
        }

        bool instruction_prefix(u32 index, u32 &offset, u32 &cycles, u32 &retired) const {
            if (!instruction_slot(index)) return false;
            if (const auto *region = region_data()) {
                const auto &site = region->sites[index];
                offset = site.eip - region->graph.blocks.front().pc;
                cycles = site.local_cycles;
                retired = site.local_retired;
            } else {
                offset = cycles = 0;
                retired = index;
                for (u32 n = 0; n < index; ++n) {
                    offset += cells[n].length;
                    cycles += cells[n].modeled_cycles;
                }
            }
            return true;
        }

        u32 &source_page(u32 n) { return n < 2 ? page[n] : extra_sources->sources[n - 2].physical; }
        u32 source_page(u32 n) const { return n < 2 ? page[n] : extra_sources->sources[n - 2].physical; }
        u32 &source_version(u32 n) { return n < 2 ? page_version[n] : extra_sources->sources[n - 2].version; }
        u32 source_version(u32 n) const { return n < 2 ? page_version[n] : extra_sources->sources[n - 2].version; }
        void append_source_page(u32 physical, u32 version) {
            assert(page_count < max_source_pages);
            if (page_count == 2 && !extra_sources)
                extra_sources = std::make_unique<cold_owner_data>();
            source_page(page_count) = physical;
            source_version(page_count) = version;
            ++page_count;
        }

        u32 source_begin(u32 n) const {
            return n ? source_page(n) << 12 : physical_start;
        }

        u32 source_size(u32 n) const {
            const u32 first_room = 4096u - (physical_start & 0xfffu);
            const u32 preceding = n ? first_room + (n - 1) * 4096u : 0;
            return preceding >= byte_span ? 0 :
                std::min<u32>(byte_span - preceding, n ? 4096u : first_room);
        }

        template<class F> void visit_source_spans(F &&visit) const {
            if (const auto *region = region_data()) {
                for (const auto &span : region->sources)
                    visit(span.offset, span.physical, span.length);
                return;
            }
            u32 offset = 0;
            for (u32 n = 0; n < page_count; ++n) {
                const u32 length = source_size(n);
                visit(offset, source_begin(n), length);
                offset += length;
            }
        }

        u32 source_linear_page_offset(u32 n) const {
            const auto *region = region_data();
            return region ? region->page_offsets[n] : n * 4096u;
        }

        u32 dispatch_source_count() const {
            const auto *region = region_data();
            return region ? static_cast<u32>(region->sources.size()) : page_count;
        }

        host_dispatch_source_span dispatch_source(u32 n) const {
            if (const auto *region = region_data()) {
                const auto &span = region->sources[n];
                const u32 begin = span.physical & 4095u;
                return {span.physical >> 12, (start_linear + span.offset) >> 12,
                        begin, begin + span.length};
            }
            const u32 begin = source_begin(n) & 4095u;
            return {source_page(n), ((start_linear >> 12) + n) & 0xfffffu,
                    begin, begin + source_size(n)};
        }

        u32 dispatch_primary_bytes() const {
            const auto *region = region_data();
            return region ? region->sources.front().length : byte_span;
        }
    };
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    [[gnu::noinline, nodiscard]] bool rearm_cached_block_sources(const decoded_block &block)
        requires(hot_slow);
#endif

#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    std::unique_ptr<decoded_block> host_dispatch_resolver_block;
#endif


    struct logical_block_key {
        u32 physical_start{};
        u64 code_hash{};
        u16 instruction_count{};
        u16 byte_span{};
        u8 mode{};

        bool operator==(const logical_block_key &other) const {
            return physical_start == other.physical_start &&
                   code_hash == other.code_hash &&
                   instruction_count == other.instruction_count &&
                   byte_span == other.byte_span && mode == other.mode;
        }
    };

    [[nodiscard]] static logical_block_key logical_key_of(const decoded_block &block) {
        return {
            .physical_start = block.physical_start,
            .code_hash = block.code_hash,
            .instruction_count = block.instruction_count,
            .byte_span = block.byte_span,
            .mode = block.mode,
        };
    }

    struct logical_block_key_hash {
        size_t operator()(const logical_block_key &key) const {
            u64 hash = 1469598103934665603ull;
            const auto mix = [&](u64 value) {
                hash ^= value;
                hash *= 1099511628211ull;
            };
            mix(key.physical_start);
            mix(key.code_hash);
            mix((static_cast<u64>(key.instruction_count) << 16) | key.byte_span);
            mix(key.mode);
            return static_cast<size_t>(hash);
        }
    };

    struct logical_block_hotness {
        u64 lifetimes{};
        u64 entries{};
        u64 instructions{};
        u64 guest_visits{};
        u64 guest_cycles{};
    };

    static constexpr u32 persistent_front_cache_size = 1 << 14;
    static constexpr u32 block_hotness_threshold_count = 10;
    static constexpr u32 block_hotness_thresholds[block_hotness_threshold_count] = {
        1, 2, 4, 8, 16, 32, 64, 128, 256, 1024,
    };

#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    static constexpr size_t persistent_slab_shift = 8;
    static constexpr size_t persistent_slab_size = 1u << persistent_slab_shift;
    using persistent_slab = std::array<decoded_block, persistent_slab_size>;
    std::vector<std::unique_ptr<persistent_slab>> persistent_slabs{};
    size_t persistent_block_count{};
    std::unordered_multimap<u64, decoded_block *> persistent_index{};
    std::unique_ptr<decoded_block *[]> persistent_front_cache{};
    std::unordered_map<u64, decoded_block *> persistent_current{};
    decoded_block *pending_persistent_block{};
    std::unordered_set<u64> para_region_refused{};
    // TEMP diag (uncommitted): why each decoded entry did or did not become a region (PC_CI_REGION_WHY=path).
    std::unordered_map<u32, u32> diag_region_why{};
    mutable u8 diag_region_unsupported{};
    decoded_block *para_region_superseded{};
    u64 para_region_fallbacks{};
    void supersede_refused_region() {
        if (!para_region_superseded) return;
        para_region_superseded->valid = false;
        para_region_superseded = nullptr;
    }

    static constexpr u64 persistent_block_key(
        u32 physical, u32 linear, u8 mode, u32 map_generation) {
        u64 key = (static_cast<u64>(mode) << 32) | physical;
        key ^= static_cast<u64>(linear) * 0x9E3779B97F4A7C15ull;
        key ^= static_cast<u64>(map_generation) * 0xD6E8FEB86659FD93ull;
        key ^= key >> 29;
        return key;
    }

    decoded_block *allocate_pending_persistent_block() {
        discard_pending_persistent_block();
        const size_t slab = persistent_block_count >> persistent_slab_shift;
        if (slab == persistent_slabs.size())
            persistent_slabs.push_back(std::make_unique<persistent_slab>());
        pending_persistent_block =
            &(*persistent_slabs[slab])[
                persistent_block_count & (persistent_slab_size - 1)];
        *pending_persistent_block = decoded_block{};
        return pending_persistent_block;
    }

    void discard_pending_persistent_block() {
        if (!pending_persistent_block) return;
        *pending_persistent_block = decoded_block{};
        pending_persistent_block = nullptr;
    }
#endif
    template<typename F>
    void for_each_retained_decoded(F &&fn) {
        for (size_t n = 0; n < persistent_block_count; n++)
            fn((*persistent_slabs[n >> persistent_slab_shift])[
                n & (persistent_slab_size - 1)]);
    }
    std::unique_ptr<u32[]> code_page_version{};
    std::unique_ptr<u8[]> code_page_state{};
#if !defined(__aarch64__)
    u32 host_mmu_code_write_retry_page{0xFFFF'FFFFu};
    bool host_mmu_code_write_dispatch_committed{};
#endif
    host_fault::rep_batch_snapshot ci_fault_rep_batch{};
    bool native_code_write_land_pending{};
    bool native_code_write_ci_resume_pending{};
    bool native_memory_reflect_ci_resume_pending{};
    bool native_code_write_ci_resume_exit_after_retry{};
    struct ci_source_store_successor {
        decoded_block *owner{};
        decoded_cell *writer{};
        decoded_cell *successor{};
        cached_insfunc original{};
    } ci_source_store_exit{};
    u32 native_checked_write_source_start[2]{UINT32_MAX, UINT32_MAX};
    u32 native_checked_write_source_end[2]{};
    bool native_checked_write_self_invalidated{};
    std::unique_ptr<u64[]> code_page_spans{};
    std::unique_ptr<u32[]> code_byte_map_index{};
    std::vector<std::unique_ptr<u64[]>> code_byte_maps{};
    void mark_code_byte(u32 physical) {
        if (!code_byte_map_index) code_byte_map_index = std::make_unique<u32[]>(1u << 20);
        u32 &slot = code_byte_map_index[physical >> 12];
        if (!slot) {
            code_byte_maps.push_back(std::make_unique<u64[]>(64));
            slot = static_cast<u32>(code_byte_maps.size());
        }
        code_byte_maps[slot - 1][(physical & 0xFFFu) >> 6] |= 1ull << (physical & 63u);
    }

    [[nodiscard]] bool code_bytes_overlap(u32 physical, u32 size) const {
        if (!code_byte_map_index) return true;
        const u32 slot = code_byte_map_index[physical >> 12];
        if (!slot) return true;
        const u64 *map = code_byte_maps[slot - 1].get();
        const u32 off = physical & 0xFFFu;
        const u32 end = std::min<u32>(0x1000u, off + size);
        for (u32 b = off; b < end; ++b)
            if (map[b >> 6] & (1ull << (b & 63u))) return true;
        return false;
    }

    void clear_code_bytes(u32 physical, u32 size) {
        if (!code_byte_map_index) return;
        const u32 slot = code_byte_map_index[physical >> 12];
        if (!slot) return;
        u64 *map = code_byte_maps[slot - 1].get();
        const u32 off = physical & 0xFFFu;
        const u32 end = std::min<u32>(0x1000u, off + size);
        for (u32 b = off; b < end; ++b) map[b >> 6] &= ~(1ull << (b & 63u));
    }
#if defined(PC_CHURN_CENSUS) || defined(PC_CI_RUNTIME_PROFILES)
    u64 bump_total{}, bump_offspan{};
#endif
#if defined(PC_CODE_WRITE_CENSUS)
    struct code_write_site { u64 writes{}, native{}; u32 physical{}, block_eip{}; };
    struct code_write_target { u64 writes{}; u32 eip{}, size{}; };
    struct code_revalidate_page { u64 equal{}, differ{}; };
    bool code_write_census{test_env("PC_CODE_WRITE_CENSUS") != nullptr};
    std::unordered_map<u64, code_write_site> code_write_sites{};
    std::unordered_map<u32, code_write_target> code_write_targets{};
    std::unordered_map<u32, code_revalidate_page> code_revalidate_pages{};
    [[gnu::noinline, gnu::cold]] void note_code_write_census(u32 physical, u32 size) {
        const u64 key = (static_cast<u64>(regs.CR3 >> 12) << 32) | regs.EIP;
        auto &site = code_write_sites[key];
        site.writes++;
        site.native += native_executing;
        site.physical = physical;
        site.block_eip = cached_block_start_eip;
        auto &target = code_write_targets[physical];
        target.writes++;
        target.eip = regs.EIP;
        target.size = size;
    }
    struct code_revalidate_block { u64 equal{}, differ{}; u32 linear{}, physical{}, bytes{}, cells{}; u8 path{}; };
    std::unordered_map<const void *, code_revalidate_block> code_revalidate_blocks{};
    u8 code_revalidate_path{};
    void note_code_revalidate_census(u32 page, bool equal, const decoded_block &block);
    struct code_entry_site { u64 count{}; u16 cs{}; u8 mode{}; u32 cs_base{}; };
    std::unordered_map<u64, code_entry_site> code_entry_sites{};
    u64 publish_refusals[12]{};
    struct code_entry_key { u64 entries{}, stable{}; u8 mode{}; };
    std::unordered_map<u64, code_entry_key> code_entry_keys{};
    u64 coverage_ci_blocks[5]{}, coverage_ci_instructions[5]{}, coverage_native_c_entries[5]{};
    u64 coverage_helper[0x200]{};
    struct coverage_ci_block { u64 entries{}, instructions{}; u8 mode{}; u16 cs{}; };
    std::unordered_map<u32, coverage_ci_block> coverage_ci_hot{};
    std::unordered_map<u32, coverage_ci_block> coverage_native_hot{};
    struct coverage_exit_site { u64 entries{}; u32 cs{}; u16 opcode{}; u8 mode{}; };
    std::unordered_map<u64, coverage_exit_site> coverage_ci_exit{};
    u64 string_ci_exit_class[3]{};
    [[nodiscard]] static u32 coverage_class(u8 mode) {
        if (!(mode & 2u)) return 0; // real mode
        if (mode & 4u) return 1; // V86
        if (!(mode & 1u)) return 2; // 16-bit protected mode
        return ((mode >> 3) & 3u) == 3 ? 4 : 3; // 32-bit user / kernel
    }

    void note_entry_census() {
        const u64 stable = native_host_dispatch_stable_key(native_mask_compute());
        const u8 mode = cached_block_mode();
        auto &ek = code_entry_keys[stable * 0x9E3779B97F4A7C15ull + mode];
        ek.entries++;
        ek.stable = stable;
        ek.mode = mode;
        const u64 key = (static_cast<u64>(regs.CR3 >> 12) << 32) | (segd[SEG_CS].base + regs.EIP);
        auto &e = code_entry_sites[key];
        e.count++;
        e.cs = regs.CS;
        e.mode = cached_block_mode();
        e.cs_base = segd[SEG_CS].base;
    }

    void note_block_entry_census(const decoded_block &block) {
        const u32 c = coverage_class(block.mode);
        if (block.native_live) {
            coverage_native_c_entries[c]++;
            auto &hot = coverage_native_hot[block.start_linear];
            hot.entries++;
            hot.instructions += block.instruction_count;
            hot.mode = block.mode;
            hot.cs = regs.CS;
        }
        else {
            coverage_ci_blocks[c]++;
            coverage_ci_instructions[c] += block.instruction_count;
            auto &hot = coverage_ci_hot[block.start_linear];
            hot.entries++;
            hot.instructions += block.instruction_count;
            hot.mode = block.mode;
            hot.cs = regs.CS;
        }
    }

    void note_ci_exit_census() {
        const auto *owner = static_cast<const decoded_block *>(native_burst_ci);
        const u32 cell = native_burst_ci_cell;
        auto &site = coverage_ci_exit[(static_cast<u64>(owner->start_linear) << 16) | (cell & 0xFFFFu)];
        site.entries++;
        site.cs = regs.CS;
        site.mode = owner->mode;
        if (cell < owner->cells.size()) {
            const auto &dc = owner->cells[cell];
            site.opcode = dc.opcode == 0x0F ? static_cast<u16>(0x100u + dc.opcode2) : dc.opcode;
            if ((dc.opcode >= 0xa4 && dc.opcode <= 0xa7) || (dc.opcode >= 0xaa && dc.opcode <= 0xaf))
                string_ci_exit_class[regs.F.DF ? 0 :
                    !dc.asize32 && dc.rep && (regs.ECX >> 16) ? 1 : 2]++;
        }
    }

    void note_helper_census(const decoded_cell &cell) {
        coverage_helper[cell.opcode == 0x0F ? 0x100u + cell.opcode2 : cell.opcode]++;
    }

    void note_publish_refusal(u32 reason) { publish_refusals[reason]++; }
    void note_revalidate_path(u8 path) { code_revalidate_path = path; }
 public:
    void print_code_write_census(u64 frame) {
        if (!code_write_census) return;
        const auto top = [](auto &map, size_t n, auto weight) {
            std::vector<std::pair<typename std::decay_t<decltype(map)>::key_type,
                                  typename std::decay_t<decltype(map)>::mapped_type>> v(map.begin(), map.end());
            std::sort(v.begin(), v.end(), [&](auto &a, auto &b) { return weight(a.second) > weight(b.second); });
            if (v.size() > n) v.resize(n);
            return v;
        };
        u64 total = 0;
        for (auto &[k, s] : code_write_sites) total += s.writes;
        fprintf(stderr, "[code-write-census] frame=%llu decoded-byte-writes=%llu sites=%zu targets=%zu\n",
                static_cast<unsigned long long>(frame), static_cast<unsigned long long>(total), code_write_sites.size(),
                code_write_targets.size());
        for (auto &[k, s] : top(code_write_sites, 12, [](auto &s) { return s.writes; }))
            fprintf(stderr, "  writer cr3=%05llx eip=%08x writes=%llu native=%llu last-phys=%08x block=%08x\n",
                    (unsigned long long)(k >> 32), (u32)k, (unsigned long long)s.writes,
                    (unsigned long long)s.native, s.physical, s.block_eip);
        for (auto &[phys, t] : top(code_write_targets, 12, [](auto &t) { return t.writes; })) {
            u8 bytes[16]{};
            for (u32 b = 0; b < 16; b++)
                if (const u8 *ram = ram_at((phys & ~15u) + b, 1)) bytes[b] = *ram;
            fprintf(stderr, "  target phys=%08x size=%u writes=%llu eip=%08x bytes@%08x:",
                    phys, t.size, (unsigned long long)t.writes, t.eip, phys & ~15u);
            for (u8 v : bytes) fprintf(stderr, " %02x", v);
            fprintf(stderr, "\n");
        }
        for (auto &[page, p] : top(code_revalidate_pages, 8, [](auto &p) { return p.equal + p.differ; }))
            fprintf(stderr, "  revalidate page=%05x equal=%llu differ=%llu\n", page,
                    (unsigned long long)p.equal, (unsigned long long)p.differ);
        for (auto &[blk, b] : top(code_revalidate_blocks, 10, [](auto &b) { return b.equal + b.differ; }))
            fprintf(stderr, "  revalidate block=%p linear=%08x phys=%08x bytes=%u cells=%u equal=%llu differ=%llu paths=%02x\n",
                    blk, b.linear, b.physical, b.bytes, b.cells, (unsigned long long)b.equal,
                    (unsigned long long)b.differ, b.path);
        fprintf(stderr, "  revalidate distinct-blocks=%zu\n", code_revalidate_blocks.size());
        u64 entries = 0;
        for (auto &[k, e] : code_entry_sites) entries += e.count;
        fprintf(stderr, "  entries total=%llu distinct=%zu refusals: cpl=%llu vm86=%llu cs-base=%llu mode=%llu rearm=%llu version=%llu span=%llu translate=%llu seg-hot: claim-fail=%llu ineligible=%llu full=%llu claims=%llu\n",
                static_cast<unsigned long long>(entries), code_entry_sites.size(),
                static_cast<unsigned long long>(publish_refusals[0]), static_cast<unsigned long long>(publish_refusals[1]),
                static_cast<unsigned long long>(publish_refusals[2]), static_cast<unsigned long long>(publish_refusals[3]),
                static_cast<unsigned long long>(publish_refusals[4]), static_cast<unsigned long long>(publish_refusals[5]),
                static_cast<unsigned long long>(publish_refusals[6]), static_cast<unsigned long long>(publish_refusals[7]),
                static_cast<unsigned long long>(publish_refusals[8]), static_cast<unsigned long long>(publish_refusals[9]),
                static_cast<unsigned long long>(publish_refusals[10]), static_cast<unsigned long long>(publish_refusals[11]));
        for (auto &[k, e] : top(code_entry_sites, 24, [](auto &e) { return e.count; })) {
            fprintf(stderr, "  entry cr3=%05llx lin=%08x cs=%04x base=%08x mode=%02x count=%llu bytes[-12..+12]:",
                    (unsigned long long)(k >> 32), (u32)k, e.cs, e.cs_base, e.mode,
                    (unsigned long long)e.count);
            for (u32 b = 0; b < 24; b++) {
                const u32 lin = (u32)k - 12 + b;
                u32 phys = 0;
                const u8 *ram = peek_translate(lin, phys) ? ram_at(phys, 1) : nullptr;
                fprintf(stderr, b == 12 ? " |%02x" : " %02x", ram ? *ram : 0xEEu);
            }
            fprintf(stderr, "\n");
        }
        code_entry_sites.clear();
        {
            static const char *const names[5] = {"real", "v86", "pm16", "pm32-kernel", "pm32-user"};
            fprintf(stderr, "  coverage CI blocks/instructions (native entered from C):");
            for (u32 c = 0; c < 5; c++)
                fprintf(stderr, " %s=%llu/%llu(%llu)", names[c], static_cast<unsigned long long>(coverage_ci_blocks[c]),
                        static_cast<unsigned long long>(coverage_ci_instructions[c]),
                        static_cast<unsigned long long>(coverage_native_c_entries[c]));
            fprintf(stderr, "\n");
            std::vector<std::pair<u64, u32>> helpers;
            u64 helper_total = 0;
            for (u32 op = 0; op < 0x200; op++)
                if (coverage_helper[op]) {
                    helpers.push_back({coverage_helper[op], op});
                    helper_total += coverage_helper[op];
                }
            std::sort(helpers.begin(), helpers.end(), std::greater<>());
            fprintf(stderr, "  helper cells total=%llu:", static_cast<unsigned long long>(helper_total));
            for (size_t n = 0; n < helpers.size() && n < 16; n++)
                fprintf(stderr, " %s%02x=%llu", helpers[n].second >= 0x100 ? "0f" : "",
                        helpers[n].second & 0xFF, static_cast<unsigned long long>(helpers[n].first));
            fprintf(stderr, "\n");
            std::fill(std::begin(coverage_ci_blocks), std::end(coverage_ci_blocks), 0);
            std::fill(std::begin(coverage_ci_instructions), std::end(coverage_ci_instructions), 0);
            std::fill(std::begin(coverage_native_c_entries), std::end(coverage_native_c_entries), 0);
            std::fill(std::begin(coverage_helper), std::end(coverage_helper), 0);
            for (auto &[lin, b] : top(coverage_ci_hot, 16, [](auto &b) { return b.instructions; })) {
                fprintf(stderr, "  ci-hot lin=%08x cs=%04x mode=%02x entries=%llu instructions=%llu bytes:",
                        lin, b.cs, b.mode, (unsigned long long)b.entries,
                        (unsigned long long)b.instructions);
                for (u32 k = 0; k < 16; k++) {
                    u32 phys = 0;
                    const u8 *ram = peek_translate(lin + k, phys) ? ram_at(phys, 1) : nullptr;
                    fprintf(stderr, " %02x", ram ? *ram : 0xEEu);
                }
                fprintf(stderr, "\n");
            }
            coverage_ci_hot.clear();
            for (auto &[lin, b] : top(coverage_native_hot, 24, [](auto &b) { return b.entries; })) {
                fprintf(stderr, "  native-c-hot lin=%08x cs=%04x mode=%02x entries=%llu icount=%llu bytes:",
                        lin, b.cs, b.mode, (unsigned long long)b.entries,
                        (unsigned long long)(b.entries ? b.instructions / b.entries : 0));
                for (u32 k = 0; k < 16; k++) {
                    u32 phys = 0;
                    const u8 *ram = peek_translate(lin + k, phys) ? ram_at(phys, 1) : nullptr;
                    fprintf(stderr, " %02x", ram ? *ram : 0xEEu);
                }
                fprintf(stderr, "\n");
            }
            coverage_native_hot.clear();
            {
                std::unordered_map<u32, u64> by_opcode;
                u64 total = 0;
                for (const auto &[key, site] : coverage_ci_exit) {
                    by_opcode[site.opcode] += site.entries;
                    total += site.entries;
                }
                std::vector<std::pair<u64, u32>> ops;
                for (const auto &[op, n] : by_opcode) ops.push_back({n, op});
                std::sort(ops.begin(), ops.end(), std::greater<>());
                fprintf(stderr, "  ci-exits string: df=%llu a16-rep-count-upper=%llu other=%llu\n",
                        static_cast<unsigned long long>(string_ci_exit_class[0]),
                        static_cast<unsigned long long>(string_ci_exit_class[1]),
                        static_cast<unsigned long long>(string_ci_exit_class[2]));
                std::fill(std::begin(string_ci_exit_class), std::end(string_ci_exit_class), 0);
                fprintf(stderr, "  ci-exits total=%llu:", static_cast<unsigned long long>(total));
                for (size_t n = 0; n < ops.size() && n < 16; n++)
                    fprintf(stderr, " %s%02x=%llu", ops[n].second >= 0x100 ? "0f" : "",
                            ops[n].second & 0xFF, static_cast<unsigned long long>(ops[n].first));
                fprintf(stderr, "\n");
                for (auto &[key, site] : top(coverage_ci_exit, 12, [](auto &b) { return b.entries; }))
                    fprintf(stderr, "  ci-exit lin=%08x cell=%u cs=%04x mode=%02x op=%s%02x entries=%llu\n",
                            static_cast<u32>(key >> 16), static_cast<u32>(key & 0xFFFF), site.cs, site.mode,
                            site.opcode >= 0x100 ? "0f" : "", site.opcode & 0xFF,
                            (unsigned long long)site.entries);
                coverage_ci_exit.clear();
            }
        }
        fprintf(stderr, "  hot-banks seen=%u", static_cast<u32>(native_host_dispatch_seen_keys));
        for (u32 b = 0; b < native_host_dispatch_seen_keys; b++)
            fprintf(stderr, " [bank%u mode=%02x key=%016llx]", b, native_host_dispatch_seen_mode[b],
                    static_cast<unsigned long long>(native_host_dispatch_seen_key[b]));
        fprintf(stderr, " rekeys=%llu", static_cast<unsigned long long>(native_host_dispatch_rekeys));
        fprintf(stderr, " current-bank=%u\n", static_cast<u32>(native_host_dispatch_active_bank));
        for (auto &[k, ek] : top(code_entry_keys, 8, [](auto &ek) { return ek.entries; }))
            fprintf(stderr, "  entry-key mode=%02x key=%016llx entries=%llu\n", ek.mode,
                    (unsigned long long)ek.stable, (unsigned long long)ek.entries);
        code_entry_keys.clear();
        if (census_resolver_hist) {
            std::vector<std::pair<u64, u32>> hot;
            u64 total = 0;
            for (u32 n = 0; n < (1u << 20); n++)
                if (census_resolver_hist[n]) {
                    total += census_resolver_hist[n];
                    hot.push_back({census_resolver_hist[n], n});
                }
            std::sort(hot.begin(), hot.end(), std::greater<>());
            fprintf(stderr, "  resolver-seams total=%llu distinct=%zu\n", static_cast<unsigned long long>(total), hot.size());
            for (size_t n = 0; n < hot.size() && n < 24; n++) {
                const u32 lin = census_resolver_tag ? census_resolver_tag[hot[n].second] : hot[n].second;
                fprintf(stderr, "  resolver eip=%08x count=%llu bytes:", lin,
                        static_cast<unsigned long long>(hot[n].first));
                for (u32 b = 0; b < 12; b++) {
                    u32 phys = 0;
                    const u8 *ram = peek_translate(lin + b, phys) ? ram_at(phys, 1) : nullptr;
                    fprintf(stderr, " %02x", ram ? *ram : 0xEEu);
                }
                fprintf(stderr, "\n");
            }
            std::fill_n(census_resolver_hist, 1u << 20, 0ull);
        }
        std::fill(std::begin(publish_refusals), std::end(publish_refusals), 0);
        code_revalidate_blocks.clear();
        code_write_sites.clear();
        code_write_targets.clear();
        code_revalidate_pages.clear();
    }
#else
    static constexpr bool code_write_census = false;
    static void note_code_write_census(u32, u32) {}
    static void note_code_revalidate_census(u32, bool, const decoded_block &) {}
    static void note_entry_census() {}
    static void note_block_entry_census(const decoded_block &) {}
    static void note_ci_exit_census() {}
    static void note_helper_census(const decoded_cell &) {}
    static void note_publish_refusal(u32) {}
    static void note_revalidate_path(u8) {}
 public:
    static void print_code_write_census(u64) {}
#endif
#if defined(PC_CHURN_CENSUS)
    struct churn_census {
        u64 begin_block, block_current, revalidate, hash_calls, hash_bytes, publish_dispatch,
            link_block, fault_publish, code_write_note, dispatch_validate;
        u64 promote_retire, tier_retire;
        u64 seam_entry, seam_release;
        u64 seam_kind[12];
    };
    mutable churn_census churn{};
#endif
    // PC: the A0000-FFFFF legacy hole of VGA memory, option ROMs and BIOS shadow.
    u32 host_mmu_hole_first_page{}, host_mmu_hole_end_page{};
    [[nodiscard]] bool host_mmu_hole_page(u32 page) const {
        return page >= host_mmu_hole_first_page && page < host_mmu_hole_end_page;
    }
#if defined(PC_CHURN_CENSUS)
    void print_churn_census(u64 frame) const {
        fprintf(stderr, "[x86-churn] frame=%llu begin=%llu current=%llu revalidate=%llu "
                "hash=%llu hash-bytes=%llu publish=%llu link=%llu fault-publish=%llu "
                "code-write=%llu validate=%llu bumps=%llu offspan=%llu epoch=%llu "
                "seam-in=%llu seam-out=%llu promote-retire=%llu tier-retire=%llu\n",
                static_cast<unsigned long long>(frame), (unsigned long long)churn.begin_block,
                (unsigned long long)churn.block_current, (unsigned long long)churn.revalidate,
                (unsigned long long)churn.hash_calls, (unsigned long long)churn.hash_bytes,
                (unsigned long long)churn.publish_dispatch, (unsigned long long)churn.link_block,
                (unsigned long long)churn.fault_publish, (unsigned long long)churn.code_write_note,
                (unsigned long long)churn.dispatch_validate, static_cast<unsigned long long>(bump_total),
                static_cast<unsigned long long>(bump_offspan), static_cast<unsigned long long>(mapping_epoch),
                (unsigned long long)churn.seam_entry, (unsigned long long)churn.seam_release,
                (unsigned long long)churn.promote_retire, (unsigned long long)churn.tier_retire);
        static const char *const kinds[12] = {"resolver", "owner", "guard", "validation",
            "validation-many", "validation-region", "dynamic", "forced", "ci-thunk",
            "resume", "resume-flags", "other"};
        fprintf(stderr, "[x86-seam-kinds] frame=%llu", static_cast<unsigned long long>(frame));
        for (u32 n = 0; n < 12; n++)
            if (churn.seam_kind[n])
                fprintf(stderr, " %s=%llu", kinds[n], (unsigned long long)churn.seam_kind[n]);
        fprintf(stderr, "\n");
    }
#else
    static void print_churn_census(u64) {}
#endif
 private:
    decoded_block *active_cached_block{};
    decoded_block *pending_decode_block{};
    const decoded_cell *executing_cell{};
    u32 cached_block_start_eip{};
    u32 cached_cell_index{};
    u32 cached_cell_offset{};
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    u32 cached_chain_settled_cells{};
#endif
    u32 cached_chain_settled_cycles{};
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    void trace_native_ci_clock(const char *kind, u32 prefix = 0);
    u64 boundary_physical_tick{};
#endif
    u32 immediate_index{};
    u32 mapping_epoch{1};
    static constexpr u32 fetch_a_cache_size = 256;
    struct fetch_a_cache_entry { u64 tag{}; };
    std::array<fetch_a_cache_entry, fetch_a_cache_size> fetch_a_cache{};
    u32 fetch_a_generation{1};
    u32 fetch_a_link_mutation_generation{1};
    u64 fetch_a_link_epoch{1};
#if defined(PC_FETCH_A_PROFILE)
    u64 fetch_a_entries{}, fetch_a_hits{}, fetch_a_misses{};
    u64 fetch_a_collisions{};
    u64 fetch_a_pde_reads{}, fetch_a_pte_reads{}, fetch_a_pde_writes{}, fetch_a_pte_writes{};
    u64 fetch_a_publishes{}, fetch_a_track_failures{}, fetch_a_invalidations{};
#endif
    void refresh_fetch_a_link_epoch() {
        fetch_a_link_epoch = (static_cast<u64>(host_mmu_context_token) << 32) |
                             fetch_a_link_mutation_generation;
    }

    void set_host_mmu_context_token(u32 token) {
        host_mmu_context_token = token;
        refresh_fetch_a_link_epoch();
    }

    void invalidate_fetch_a_cache(bool invalidate_links = true) {
        if (invalidate_links) {
            if (++fetch_a_link_mutation_generation == 0)
                fetch_a_link_mutation_generation = 1;
            refresh_fetch_a_link_epoch();
        }
        if (++fetch_a_generation == 0) {
            fetch_a_generation = 1;
            for (auto &entry : fetch_a_cache) entry.tag = 0;
        }
#if defined(PC_FETCH_A_PROFILE)
        fetch_a_invalidations++;
#endif
    }
    [[gnu::noinline, gnu::cold, gnu::visibility("hidden")]]
    void note_cached_fetch_page_miss(
        u32 linear, u64 tag, fetch_a_cache_entry &cached);
    u64 *cached_chain_master_cycles{};
    const i64 *cached_chain_next_event{};
    u64 cached_chain_fallback_deadline{};
    u64 cached_chain_deadline{};
#if defined(EMUSYNE_X64_PARA)
    u64 native_start_deadline_limit{UINT64_MAX};
#endif
    u64 cached_region_checkpoint_cycles{};
    // REP is restartable at an iteration boundary.
    u64 *rep_master_cycles{};
    u64 standalone_bus_wait{};
    const i64 *rep_next_event{};
    u64 rep_fallback_deadline{};
    static constexpr u32 rep_count_unbounded = ~u32{0};
    u32 rep_count{rep_count_unbounded};
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    u32 cached_chain_retired{};
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    u32 native_lockstep_retired_hint{};
    u32 native_lockstep_retired_base{};
    bool native_lockstep_single_artifact{};
#endif
    bool cached_chain_active{};
    bool cached_chain_guard_miss{};
    bool cached_chain_force_checked{};
    bool cached_chain_enabled{true};
    u64 *cached_guard_observer{};
    cached_mov_leaf_observer_state *cached_mov_leaf_observer{};
    bool cached_chain_host_mmu{};
    bool physical_block_cache_enabled{true};
    bool stack_cache_enabled{true};
    bool string_batch_enabled{true};
    bool software_mmu_enabled{true};
    bool extended_mode_key_enabled{true};
    bool restart_eip_only{};
#if defined(PC_CI_RUNTIME_PROFILES)
    bool block_hotness_enabled{};
    bool block_hotness_profile{};
    bool block_onehit_open{};
    logical_block_key block_onehit_key{};
    u64 block_onehit_started_at{};
    u64 block_profile_guest_visits{}, block_profile_guest_cycles{};
    u64 block_profile_singletons{}, block_profile_singleton_cycles{};
    u64 block_profile_idle_cycles{}, block_profile_clock_regressions{};
    bool block_profile_window_started{};
    u64 block_profile_first_master{}, block_profile_last_master{};
    u64 block_profile_lifetimes{};
    u64 block_profile_entries{};
    u64 block_profile_instructions{};
    u64 block_profile_hot_blocks[block_hotness_threshold_count]{};
    u64 block_profile_future_entries[block_hotness_threshold_count]{};
    u64 block_profile_future_instructions[block_hotness_threshold_count]{};
    u64 block_profile_empty_slots{};
    u64 block_profile_physical_aliases{};
    u64 block_profile_mapping_aliases{};
    u64 block_profile_mode_aliases{};
    u64 block_profile_code_changes{};
    std::unique_ptr<std::unordered_map<logical_block_key, logical_block_hotness,
                                       logical_block_key_hash>> logical_block_profile{};
    bool block_hotness_profile_dumped{};
#endif
    friend struct x86_native_jit<V>;
    friend struct x86_region_test_access<V>;
    friend struct x86_limited_cs_test_access<V>;
    void *native_state{};
#if defined(PC_CI_RUNTIME_PROFILES)
    bool native_stats_log{};
#endif
    void *native_fault_artifact{};
    void *native_fault_ci_owner{};
    u32 native_fault_ci_cell{UINT32_MAX};
    u32 native_fault_guest_eip{};
    bool native_fault_guest_eip_valid{};
    u32 native_settle_prefix{};
    u32 native_port_value{};
    i64 native_rep_yield{};
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    u32 native_fault_region_retired{};
#endif
    u32 native_settle_dynamic{};
    bool native_executing{};
    bool native_interrupt_stop{};
    u8 native_para_exit_request{};
    u64 native_device_value{};
    u32 native_device_physical{};
    u8 native_guest_ts{};
    bool native_real_ts{};
    void (*native_fpu_guard_protect)(bool){};
    i32 native_fpu_guard_offset{};
    i8 native_fpu_guard_applied{-1};
    u32 native_getter_linear{};
    u32 native_getter_zero{}, native_getter_nonzero{};
    const u32 *native_getter_word{};
    u32 native_c_mxcsr{0x1F80};
    // A 16-bit REP string counts CX.
    u32 native_string_count_upper{};
    bool native_cap_reset_pending{};
    bool guest_reset_pending{}; // 8042/port-92 reset
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
    bool native_gpr_pins_live{};
#endif
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
    bool native_fault_pins_published{};
    bool native_fault_generated{};
#endif
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
    u8 native_fault_resume_entry_top{};
    bool native_fault_resume_entry_top_valid{};
#endif
    bool native_fault_ucontext{};
    bool native_fault_site_meta{};
    bool native_fault_flag_pin{};
    bool native_fault_flag_nzcv{};
    u64 native_fault_helper_reconstruct_hits{};
    u64 native_fault_helper_reconstruct_misses{};
    u64 native_fault_helper_last_return_pc{};
    u8 native_fault_helper_last_kind{};
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
    u64 native_fault_cycle_base{};
    u32 native_service_fault_site{UINT32_MAX};
    u64 native_clock_bias{};
#if defined(EMUSYNE_X64_PARA)
    inline static constexpr u8 native_budget_hreg = 13;
#endif
#if defined(EMUSYNE_X64_PARA)
    u64 native_fault_resume_cycles{};
    bool native_fault_restore_cycles{};
#endif
    struct native_fault_site_info {
        void *artifact{};
        void *ci_owner{};
        uintptr_t code_base{};
        size_t code_len{};
        u32 block_eip{};
        u32 guest_eip{};
        u32 physical_start{};
        u64 code_hash{};
        u16 cell{UINT16_MAX};
        u8 fp_variant{};
        u8 kind{};
        i8 x87_data_seg{-1};
    };
    bool native_fault_site_lookup(u64 host_pc, native_fault_site_info &out) const;
    u64 *native_rep_checkpoint_count(u64 host_pc, u64 *gprs) const;
    bool native_fault_site_publish(u64 host_pc, const u64 *host_gprs,
                                   const u64 *host_vregs, const u64 *host_flags = nullptr);
    bool native_fault_site_may_contain(u64 host_pc, u32 following_bytes = 0) const;
    bool native_artifact_source_overlap(void *artifact, u32 physical, u32 size) const;
#endif
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
#if defined(PC_CI_NATIVE_GPR_PIN_CALLER) && PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 8
    inline static constexpr u8 native_fault_flag_hreg[6] = {6, 12, 13, 14, 16, 21};
#else
    inline static constexpr u8 native_fault_flag_hreg[6] = {6, 12, 13, 14, 16, 17};
#endif
    inline static constexpr u8 native_fault_flag_pack_hreg[2] = {6, 12};
#if defined(PC_CI_NATIVE_GPR_PIN_CALLER)
#if PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 8
    inline static constexpr u8 native_gpr_pin_hreg[8] = {0, 1, 2, 3, 4, 5, 7, 17};
#elif PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 7
    inline static constexpr u8 native_gpr_pin_hreg[8] = {0, 1, 2, 3, 4, 5, 7, 21};
#elif PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 4
    inline static constexpr u8 native_gpr_pin_hreg[8] = {0, 1, 2, 3, 25, 26, 27, 28};
#else
#error "Unsupported PC_CI_NATIVE_GPR_PIN_CALLER_COUNT"
#endif
#else
    inline static constexpr u8 native_gpr_pin_hreg[8] = {21, 22, 23, 24, 25, 26, 27, 28};
#endif
#if defined(PC_CI_NATIVE_GPR_PIN_CALLER) && PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 4
    inline static constexpr u8 native_budget_hreg = 21;
#else
    inline static constexpr u8 native_budget_hreg = 26;
#endif
    bool native_fault_memory_access(u64 host_pc, const u64 *host_gprs,
                                    const u64 *host_vregs, host_fault::access &out) const;
    static constexpr u32 native_helper_return_depth = 64;
    bool native_helper_return_lookup(uintptr_t frame, native_fault_site_info &owner,
                                      uintptr_t &marker_pc, bool exact = true) const {
        for (u32 depth = 0; depth < native_helper_return_depth && frame &&
                            !(frame & (alignof(uintptr_t) - 1)); depth++) {
            uintptr_t parent{};
            uintptr_t return_pc{};
            memcpy(&parent, reinterpret_cast<const void *>(frame), sizeof(parent));
            memcpy(&return_pc, reinterpret_cast<const void *>(frame + sizeof(uintptr_t)),
                   sizeof(return_pc));
            bool found = false;
            marker_pc = return_pc;
            // AArch64 BL records the address immediately after BL.
            if (native_fault_site_may_contain(return_pc, 64))
            for (u32 delta = 0; delta <= 64; delta += 4) {
                native_fault_site_info candidate{};
                if (!native_fault_site_lookup(return_pc + delta, candidate) ||
                    (exact && candidate.kind != 2))
                    continue;
                owner = candidate;
                marker_pc = return_pc + delta;
                found = true;
                break;
            }
            if (found) return true;
            // AAPCS64 frame records rise monotonically because the stack grows downward.
            if (parent <= frame || parent - frame > (1u << 20) || (parent & 15u)) break;
            frame = parent;
        }
        return false;
    }

    bool native_fault_helper_reconstruct(uintptr_t frame) {
        native_fault_site_info owner{};
        uintptr_t pc{};
        const bool found = native_helper_return_lookup(frame, owner, pc);
        native_fault_helper_last_return_pc = pc;
        native_fault_helper_last_kind = found ? owner.kind : UINT8_MAX;
        if (!found) { ++native_fault_helper_reconstruct_misses; return false; }
        ++native_fault_helper_reconstruct_hits;
        native_fault_artifact = owner.artifact;
        native_fault_ci_owner = owner.ci_owner;
        native_fault_ci_cell = owner.cell;
        native_fault_guest_eip = owner.guest_eip;
        native_fault_guest_eip_valid = true;
        return true;
    }

    __attribute__((noinline)) void native_note_code_write(u32 physical, u32 size) {
        if (native_fault_pins_published) {
            if (native_fault_artifact &&
                native_artifact_source_overlap(native_fault_artifact, physical, size))
                native_checked_write_self_invalidated = true;
            return;
        }
        if (d.delivering) return;
        if (device_servicing) return;
        native_fault_site_info owner{};
        uintptr_t pc{};
        if (!native_helper_return_lookup(
                reinterpret_cast<uintptr_t>(__builtin_frame_address(0)), owner, pc,
                native_fault_site_meta) || !owner.artifact) {
            fprintf(stderr, "[x86-native] missing checked-write return owner: physical=%08x "
                            "size=%u pc=%llx\n", physical, size,
                    static_cast<unsigned long long>(pc));
            abort();
        }
        if (native_artifact_source_overlap(owner.artifact, physical, size))
            native_checked_write_self_invalidated = true;
    }

    __attribute__((noinline)) bool native_fault_helper_reconstruct_current() {
        return native_fault_helper_reconstruct(
            reinterpret_cast<uintptr_t>(__builtin_frame_address(0)));
    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    u64 native_fault_pin_checks{};
    u64 native_fault_pin_mismatches{};
    u64 native_fault_flag_checks{};
    u64 native_fault_flag_mismatches{};
#endif
    bool native_entry_fault_publish(void *ci_owner, bool asize32,
                                    const u64 *host_gprs, const u64 *host_vregs);
    void native_gpr_pin_fault_publish(bool relinquish = true);
#endif
    void *native_link_cache{};
    void *native_slow_link_cache{};
    static constexpr u32 NATIVE_RET_STACK = 64;
    u64 native_ret_stack[NATIVE_RET_STACK * 2]{};
    u32 native_ret_sp{};
    void *native_ret_fill_rec{};
    u32 native_ret_fill_eip{};
    void *native_burst_ci{};
    void *native_continuation_target{};
    void *native_landing_target{};
    u32 native_burst_ci_cell{UINT32_MAX};
    void *native_dispatch_validation_owner{};
    void *native_burst_prev{};
    u32 native_burst_prev_eip{};
    u32 native_burst_exit_reason{};
    u32 native_burst_exit_eip{};
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    void *native_boundary_source{};
    u32 native_boundary_entry_eip{};
#endif
    u64 native_burst_step(void *source = nullptr, u32 source_eip = 0);
    const void *native_pointer[64]{};
    u32 native_threshold{256};
    execution_config execution_options{};
    bool native_first_entry{};
    bool native_async_want{true};
    u8 x87_note_publication{X87::core::default_note_publication};
    bool sse_exact_flags{true};
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    void native_host_dispatch_init() requires(hot_slow);
    void native_host_dispatch_destroy() requires(hot_slow);
#endif
    void native_bring_up();
    void native_destroy();
    void native_reset();
    void native_dynamic_timing_changed();
    void native_board_policy_changed();
    void native_restart_catalog();
    void native_reattach_decoded();
public:
    void set_native_enabled(bool want);
    void set_native_async(bool want);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    [[nodiscard]] bool native_host_dispatch_backend_available() const requires(hot_slow) {
        return host_dispatch_publish && host_dispatch_invalidate && host_dispatch_code_write &&
            host_dispatch_invalidate_all && host_dispatch_reset &&
            native_host_dispatch_slow_aperture &&
            native_host_dispatch_landing_context && native_host_dispatch_fallback
            && native_host_dispatch_aperture
            ;
    }
    void native_host_dispatch_backend_ready() requires(hot_slow);
#endif
    void fetch_a_page_table_was_written() {
        invalidate_fetch_a_cache();
        native_ret_sp = 0;
        native_ret_fill_rec = nullptr;
        native_ret_fill_eip = 0;
    }

    [[nodiscard]] bool fetch_a_entry_proven(u32 linear) const {
        const u32 linear_page = linear >> 12;
        const u64 tag = (static_cast<u64>(fetch_a_generation) << 32) | linear_page;
        return fetch_a_cache[linear_page & (fetch_a_cache_size - 1)].tag == tag;
    }

    void host_mmu_set_context_token(u32 token, u64 key = 0) {
        set_host_mmu_context_token(token);
    }
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    void host_mmu_set_dispatch_aperture(void *base) requires(host_dispatch) {
        native_host_dispatch_context_aperture = base;
        native_mask_refresh();
    }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    void host_mmu_set_dispatch_slow_aperture(void *base) requires(hot_slow) {
        native_host_dispatch_slow_aperture = base;
        native_mask_refresh();
    }
#endif
#endif
    // macOS process: __PAGEZERO owns 0..4G.
    void set_native_el1_direct_read(bool want);
    bool configure_fpu_guard(u8 *page, void (*protect)(bool));
    void host_mmu_fault_publish_ci(const u64 *host_gprs, u64 host_pc) {
        native_fault_guest_eip_valid = false;
        if (native_executing) return;
        ci_fault::identity recovered{};
        if (!ci_fault::lookup(host_pc, host_gprs, recovered)) return;
        if (recovered.cpu != reinterpret_cast<uintptr_t>(this) || !recovered.cell)
            std::abort();
        prepare_direct_ci_exception(*reinterpret_cast<decoded_cell *>(recovered.cell));
        // Check the complete segment span before paging can raise #PF or set A/D.
        native_fault_guest_eip = segd[SEG_CS].base + regs.EIP;
        native_fault_guest_eip_valid = true;
        d.cyc += recovered.fixed_cycles;
        if (recovered.dynamic_cycles) {
            d.string_op = true;
            u64 elapsed = recovered.cycles;
            if (recovered.batch) {
                const auto &cell = *reinterpret_cast<decoded_cell *>(recovered.cell);
                const u8 op = cell.opcode & 0xFE;
                const u32 width = !(cell.opcode & 1) ? 1u : cell.osize32 ? 4u : 2u;
                if (!cell.asize32 || !cell.rep || regs.F.DF || (op != 0xA4 && op != 0xAA) ||
                    !ci_fault_rep_batch.publish(regs.ECX, regs.ESI, regs.EDI,
                        recovered.batch_iterations, width, op == 0xA4)) std::abort();
                elapsed += static_cast<u64>(recovered.batch_iterations) * cell.modeled_cycles;
            }
            if (!instruction_tick_scale || elapsed > UINT32_MAX) std::abort();
            d.cyc = static_cast<u32>(elapsed) / instruction_tick_scale;
        }
    }
    [[nodiscard]] bool host_mmu_device_promote(u64 host_pc, u64 &resume_pc);
#if defined(EMUSYNE_X64_PARA)
    bool native_helper_return_lookup_win(u64 host_pc, const u64 *host_gprs, native_fault_site_info &owner, u64 &return_pc) const;
    struct native_helper_return_slot { u64 return_pc{}, site_pc{}; u32 epoch{}; };
    mutable std::array<native_helper_return_slot, 1024> native_helper_return_cache{};
    __attribute__((noinline)) void native_note_code_write(u32 physical, u32 size);
    bool native_fault_helper_reconstruct_win(u64 host_pc, const u64 *host_gprs);
    bool native_fault_helper_reconstruct_current() {
        return native_fault_helper_reconstruct_win(0, nullptr);
    }

    void host_mmu_fault_publish_native(const u64 *host_gprs, u64 host_pc,
                                       const u64 *host_vregs, const u64 *host_flags = nullptr,
                                       const void *host_fxsave = nullptr) {
        if (!native_fault_pins_published) {
            native_fault_resume_cycles = cycles;
            native_fault_x87_resume_live = false;
        }
        native_fault_restore_cycles = false;
        if (native_executing && native_host_x87_dirty) {
            if (!host_fxsave) abort();
            std::memcpy(native_host_x87_guest, host_fxsave, 512);
            asm volatile("fninit\n\tfldcw %0\n\tldmxcsr %1" : : "m"(native_host_x87_ambient),
                "m"(*reinterpret_cast<const u32 *>(native_host_x87_ambient + 24)) : "memory");
            if (!native_host_x87_commit()) abort();
            native_mask_refresh();
            native_fault_x87_resume_live = true;
        }
        native_fault_pins_published = native_executing;
        native_fault_artifact = nullptr;
        native_fault_ci_owner = nullptr;
        native_fault_ci_cell = UINT32_MAX;
        native_fault_guest_eip_valid = false;
        native_fault_resume_entry_top_valid = false;
        native_fault_generated = false;
        native_fault_ci_decode = d;
        if (!native_executing) {
            host_mmu_fault_publish_ci(host_gprs, host_pc);
            return;
        }
        if (!native_fault_site_may_contain(host_pc)) {
            native_fault_helper_reconstruct_win(host_pc, host_gprs);
            return;
        }
        native_fault_generated = true;
        if (!native_fault_site_publish(host_pc, host_gprs, host_vregs, host_flags)) {
            fprintf(stderr, "[x86-native] missing Windows fault recipe pc=%llx\n",
                    static_cast<unsigned long long>(host_pc));
            abort();
        }
        native_fault_guest_eip = start_regs.EIP;
        native_fault_guest_eip_valid = true;
    }

    // A CPU takes an interrupt between a REP's iterations: ECX the remaining count, ESI/EDI
    // advanced. The REP resumes at its EIP.
    [[noreturn]] void native_rep_stop(const u64 *host_gprs, u64 host_pc, const u64 *host_vregs,
                                      const u64 *host_flags, const void *host_fxsave) {
        host_mmu_fault_publish_native(host_gprs, host_pc, host_vregs, host_flags, host_fxsave);
        if (!native_fault_generated) abort();
        native_rep_stops++;
        native_interrupt_stop = true;
        host_mmu_bail();
    }
    u64 native_rep_stops{};
    // A REP's host instruction: the hardware leaves RIP there while elements remain.
    [[nodiscard]] bool native_rep_stop_site(u64 host_pc) const;
    void host_mmu_fault_resume_native() {
        if (native_fault_restore_cycles) cycles = native_fault_resume_cycles;
        native_fault_restore_cycles = false;
        if (native_fault_generated) {
            const bool end = virtual_end();
            std::memset(&d.virtual_block_end, 0, 8);
            virtual_end() = end;
            d.access_cpl = -1;
        } else {
            const bool end = virtual_end();
            d = native_fault_ci_decode;
            virtual_end() = virtual_end() || end;
        }
        if (native_fault_x87_resume_live) native_host_x87_dirty = true;
        native_fault_x87_resume_live = false;
        native_fault_pins_published = false;
        if (native_fault_resume_entry_top_valid) {
            fpu.top = native_fault_resume_entry_top;
            native_fault_resume_entry_top_valid = false;
        }
        native_fault_artifact = nullptr;
        native_fault_ci_owner = nullptr;
        native_fault_ci_cell = UINT32_MAX;
        native_fault_guest_eip_valid = false;
        native_fault_generated = false;
        native_settle_dynamic = 0;
    }
#endif
    [[nodiscard]] bool native_guest_code(u64 host_pc) const;
    [[nodiscard]] u32 native_block_eip(u64 host_pc) const;
    [[nodiscard]] u64 native_checkpoint_exit(u64 host_pc) const;
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    void host_mmu_fault_publish_pins(const u64 *host_gprs, u64 host_pc, u32 linear, bool write,
                                     const u64 *host_vregs = nullptr, const u64 *host_flags = nullptr) {
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
        ci_fault_rep_batch.abandon();
        native_fault_pins_published = false;
        native_fault_resume_entry_top_valid = false;
        native_fault_artifact = nullptr;
        native_fault_ci_owner = nullptr;
        native_fault_ci_cell = UINT32_MAX;
        native_fault_guest_eip_valid = false;
        if (!native_executing) {
            host_mmu_fault_publish_ci(host_gprs, host_pc);
            return;
        }
        if (!native_gpr_pins_live) {
            if (native_fault_site_meta && host_gprs) {
                native_fault_helper_reconstruct(static_cast<uintptr_t>(host_gprs[29]));
            }
            return;
        }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if constexpr (hot_slow)
            if (!write && host_gprs && native_is_validation_load(host_pc)) {
                auto *block = *reinterpret_cast<decoded_block **>(host_gprs[24] - 16);
                if (!native_entry_fault_publish(block, block->cells.front().asize32,
                                                host_gprs, host_vregs)) abort();
                d.fetch_phys_valid = false;
                native_fault_pins_published = true;
                native_gpr_pins_live = false;
                return;
            }
#endif
        native_fault_site_info owner{};
        const bool native_site = native_fault_site_lookup(host_pc, owner);
        native_fault_artifact = native_site ? owner.artifact : nullptr;
        if (native_site) {
            native_fault_guest_eip = owner.guest_eip;
            native_fault_guest_eip_valid = true;
        }
        if (!native_site) {
            return;
        }
        native_fault_pins_published = true;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        u32 pin_values[8]{};
        const u32 *pins = nullptr;
        if (host_gprs) {
            for (u32 n = 0; n < 8; n++)
                pin_values[n] = static_cast<u32>(host_gprs[native_gpr_pin_hreg[n]]);
            pins = pin_values;
        }
        if (execution_options.native_diagnostics.verify_fault_pins && pins) [[unlikely]] {
            const u32 *const shadow[8] = {&regs.EAX, &regs.ECX, &regs.EDX, &regs.EBX,
                                          &regs.ESP, &regs.EBP, &regs.ESI, &regs.EDI};
            u32 mismatch{};
            for (u32 n = 0; n < 8; n++) mismatch |= (*shadow[n] != pins[n]) << n;
            native_fault_pin_checks++;
            if (mismatch) {
                const u64 ordinal = ++native_fault_pin_mismatches;
                if (ordinal <= 64)
                    fprintf(stderr,
                            "[x86-pin-fault] mismatch=%02x n=%llu host-pc=%016llx "
                            "linear=%08x write=%u guest=%04x:%08x block=%08x\n"
                            "  pin:    %08x %08x %08x %08x %08x %08x %08x %08x\n"
                            "  shadow: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                            mismatch, static_cast<unsigned long long>(ordinal),
                            static_cast<unsigned long long>(host_pc), linear, write,
                            regs.CS, start_regs.EIP, cached_block_start_eip,
                            pins[0], pins[1], pins[2], pins[3], pins[4], pins[5], pins[6], pins[7],
                            *shadow[0], *shadow[1], *shadow[2], *shadow[3],
                            *shadow[4], *shadow[5], *shadow[6], *shadow[7]);
                if (ordinal == 1) {
                    native_fault_site_info site{};
                    if (native_fault_site_lookup(host_pc, site))
                        fprintf(stderr,
                                "[x86-pin-site] code=%016llx+%llx/%llx block=%08x "
                                "staged-guest=%08x cell=%d phys=%08x hash=%016llx fpv=%u\n",
                                static_cast<unsigned long long>(site.code_base),
                                static_cast<unsigned long long>(host_pc - site.code_base),
                                static_cast<unsigned long long>(site.code_len), site.block_eip,
                                site.guest_eip,
                                site.cell == UINT16_MAX ? -1 : static_cast<i32>(site.cell),
                                site.physical_start,
                                static_cast<unsigned long long>(site.code_hash), site.fp_variant);
                    else
                        fprintf(stderr, "[x86-pin-site] host PC not found in a live native artifact\n");
                }
                if (ordinal == 1 && host_pc >= 512) {
                    constexpr u32 before = 512, after = 32;
                    const auto *code = reinterpret_cast<const u8 *>(host_pc - before);
                    fprintf(stderr, "[x86-pin-code] base=%016llx pc-offset=%u bytes=",
                            static_cast<unsigned long long>(host_pc - before), before);
                    for (u32 n = 0; n < before + after; n++) fprintf(stderr, "%02x", code[n]);
                    fputc('\n', stderr);
                }
            } else if (native_fault_pin_checks == 1) {
                fprintf(stderr,
                        "[x86-pin-fault] active; first fault agrees host-pc=%016llx "
                        "linear=%08x guest=%04x:%08x block=%08x\n",
                        static_cast<unsigned long long>(host_pc), linear, regs.CS,
                        start_regs.EIP, cached_block_start_eip);
            }
        }
        if (execution_options.native_diagnostics.verify_fault_pins && native_fault_flag_pin && host_gprs) [[unlikely]] {
            const u8 shadow[6] = {static_cast<u8>(regs.F.CF), regs.F.PF,
                                  static_cast<u8>(regs.F.AF), static_cast<u8>(regs.F.ZF),
                                  static_cast<u8>(regs.F.SF), static_cast<u8>(regs.F.OF)};
            u8 pin[6]{};
            if (native_fault_flag_nzcv) {
                const u64 nzcv = host_gprs[native_fault_flag_pack_hreg[0]];
                const u64 aux = host_gprs[native_fault_flag_pack_hreg[1]];
                pin[0] = static_cast<u8>((nzcv >> 29) & 1);
                pin[1] = static_cast<u8>(aux);
                pin[2] = static_cast<u8>(aux >> 8);
                pin[3] = static_cast<u8>((nzcv >> 30) & 1);
                pin[4] = static_cast<u8>((nzcv >> 31) & 1);
                pin[5] = static_cast<u8>((nzcv >> 28) & 1);
            } else {
                for (u32 n = 0; n < 6; n++)
                    pin[n] = static_cast<u8>(host_gprs[native_fault_flag_hreg[n]]);
            }
            u32 mismatch{};
            for (u32 n = 0; n < 6; n++)
                mismatch |= (shadow[n] != pin[n]) << n;
            native_fault_flag_checks++;
            if (mismatch) {
                const u64 ordinal = ++native_fault_flag_mismatches;
                if (ordinal <= 64) {
                    native_fault_site_info site{};
                    const bool found = native_fault_site_lookup(host_pc, site);
                    fprintf(stderr,
                            "[x86-flag-fault] mismatch=%02x n=%llu host-pc=%016llx "
                            "linear=%08x write=%u guest=%08x block=%08x cell=%d\n"
                            "  pin:    %02x %02x %02x %02x %02x %02x\n"
                            "  shadow: %02x %02x %02x %02x %02x %02x\n",
                            mismatch, static_cast<unsigned long long>(ordinal),
                            static_cast<unsigned long long>(host_pc), linear, write,
                            found ? site.guest_eip : 0, found ? site.block_eip : 0,
                            found && site.cell != UINT16_MAX ? static_cast<i32>(site.cell) : -1,
                            pin[0], pin[1], pin[2], pin[3], pin[4], pin[5],
                            shadow[0], shadow[1], shadow[2], shadow[3], shadow[4], shadow[5]);
                }
            } else if (native_fault_flag_checks == 1) {
                native_fault_site_info site{};
                const bool found = native_fault_site_lookup(host_pc, site);
                fprintf(stderr,
                        "[x86-flag-fault] active; first fault agrees host-pc=%016llx "
                        "guest=%08x cell=%d\n",
                        static_cast<unsigned long long>(host_pc), found ? site.guest_eip : 0,
                        found && site.cell != UINT16_MAX ? static_cast<i32>(site.cell) : -1);
            }
        }
#endif
        if (native_fault_site_meta && native_executing && native_gpr_pins_live &&
            !native_fault_site_publish(host_pc, host_gprs, host_vregs, host_flags)) {
            native_fault_site_info site{};
            const bool found = native_fault_site_lookup(host_pc, site);
            fprintf(stderr,
                    "[x86-fault-site] no metadata for native host-pc=%016llx linear=%08x "
                    "write=%u block=%08x code=+%llx/%llx cell=%d\n",
                    static_cast<unsigned long long>(host_pc), linear, write,
                    found ? site.block_eip : 0,
                    static_cast<unsigned long long>(found ? host_pc - site.code_base : 0),
                    static_cast<unsigned long long>(found ? site.code_len : 0),
                    found && site.cell != UINT16_MAX ? static_cast<i32>(site.cell) : -1);
            if (found && host_pc >= site.code_base + 32 &&
                host_pc + 16 <= site.code_base + site.code_len) {
                const auto *code = reinterpret_cast<const u8 *>(host_pc - 32);
                fprintf(stderr, "[x86-fault-site-code] ");
                for (u32 n = 0; n < 48; n++) fprintf(stderr, "%02x", code[n]);
                fputc('\n', stderr);
            }
            abort();
        }
        native_gpr_pins_live = false;
#else
#endif
    }

    void host_mmu_fault_resume_pins() {
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
        ci_fault_rep_batch.resume(regs.ECX, regs.ESI, regs.EDI);
        if (!native_fault_pins_published) return;
        native_fault_pins_published = false;
        if (native_fault_resume_entry_top_valid) {
            fpu.top = native_fault_resume_entry_top;
            native_fault_resume_entry_top_valid = false;
        }
        native_fault_ci_owner = nullptr;
        native_fault_ci_cell = UINT32_MAX;
        native_fault_guest_eip_valid = false;
        native_settle_dynamic = 0;
        native_gpr_pins_live = true;
#endif
    }
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    [[nodiscard]] bool host_mmu_validation_fault_redirect(
        u64 host_pc, u32 linear, bool write, u64 &resume_pc) requires(hot_slow) {
        if (write || !host_pc || !native_fault_pins_published ||
            !native_validation_fault_handoff ||
            !native_is_validation_load(host_pc) || can_translate_fetch(linear))
            return false;
        // A true guest fault belongs at the offending instruction, letting all earlier
        // instructions retire before the exception.
        resume_pc = reinterpret_cast<uintptr_t>(native_validation_fault_handoff);
        host_mmu_fault_resume_pins();
        return true;
    }
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    [[nodiscard]] u32 native_test_validation_entry_fault(u32 linear, u32 load_index,
                                                        const u64 *registers)
        requires(hot_slow) {
        decoded_block block;
        block.cells.emplace_back();
        block.cells.front().asize32 = true;
        void *prefix[3] = {&block, nullptr, nullptr};
        u64 host[31];
        memcpy(host, registers, sizeof host);
        host[24] = reinterpret_cast<uintptr_t>(&prefix[2]);
        assert(load_index < std::size(native_validation_load_pc));
        decltype(native_validation_load_pc) real_load_pc;
        std::copy(std::begin(native_validation_load_pc), std::end(native_validation_load_pc),
                  real_load_pc);
        void *const real_fault_handoff = native_validation_fault_handoff;
        for (u32 n = 0; n < std::size(native_validation_load_pc); ++n)
            native_validation_load_pc[n] = 0x10101010 + n * 16;
        native_validation_fault_handoff = reinterpret_cast<void *>(0x20202020);
        native_executing = true;
        native_gpr_pins_live = true;
        native_fault_flag_nzcv = true;
        native_settle_prefix = 123;
        native_settle_dynamic = 456;
        d.fetch_phys_valid = true;
        d.fetch_linear_page = linear & 0xFFFFF000u;
        const auto before = cycles;
        u64 master = 5000;
        u64 *const saved_master = cached_chain_master_cycles;
        const u64 saved_deadline = cached_chain_deadline;
        const u64 saved_bias = native_clock_bias;
        cached_chain_master_cycles = &master;
        cached_chain_deadline = 6000;
        native_clock_bias = cycles - master;
        host[native_budget_hreg] = master - cached_chain_deadline;
        const u64 pc = native_validation_load_pc[load_index];
        host_mmu_fault_publish_pins(host, pc, linear, false);
        const bool clocks_kept = cycles == before && master == 5000;
        cached_chain_master_cycles = saved_master;
        cached_chain_deadline = saved_deadline;
        native_clock_bias = saved_bias;
        u32 result = (native_fault_ci_owner == &block && native_fault_ci_cell == 0 &&
                      native_fault_pins_published && !native_gpr_pins_live) ? 1u : 0u;
        u64 resume = pc;
        if (host_mmu_validation_fault_redirect(pc, linear, false, resume)) result |= 2;
        if (resume == 0x20202020) result |= 4;
        if (clocks_kept && !native_settle_prefix && !native_settle_dynamic && !d.cyc)
            result |= 8;
        host_mmu_fault_resume_pins();
        if (native_gpr_pins_live && !native_fault_pins_published && !native_fault_ci_owner)
            result |= 16;
        std::copy(std::begin(real_load_pc), std::end(real_load_pc), native_validation_load_pc);
        native_validation_fault_handoff = real_fault_handoff;
        native_executing = native_gpr_pins_live = false;
        return result;
    }
#endif
#endif
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    [[nodiscard]] u32 native_test_demand_resume_cycle_settlement(
        u32 prefix, u32 dynamic, u32 current) {
        native_executing = true;
        native_settle_prefix = prefix;
        native_settle_dynamic = dynamic;
        native_fault_pins_published = true;
        host_mmu_fault_resume_pins();
        return settle_virtual_block_escape(current, true);
    }
#endif
#endif
    [[nodiscard]] bool host_mmu_fault_needs_segment_check(u32 linear) const {
        // Validate segmentation before paging effects.
        return linear >= 0xfffff000u && native_fault_guest_eip_valid;
    }

    void set_cached_chain_enabled(bool e) { cached_chain_enabled = e; }
    [[nodiscard]] bool configure_cached_block_clock(u64 target_hz);
    void set_cached_stack_guard_observer(u64 *counts) {
        cached_guard_observer = counts;
    }

    void set_cached_x87_memory_guard_observer(u64 *counts) {
        cached_guard_observer = counts;
    }

    void set_cached_mov_leaf_observer(cached_mov_leaf_observer_state *observer) {
        cached_mov_leaf_observer = observer;
    }
    void set_x87_mode(u8 mode);
    void set_x87_native_precision(u8 precision);
    void set_x87_note_publication(u8 policy);
    bool set_sse_exact_flags(bool exact);
    // The host FPU keeps IOC, DZC, OFC, UFC: IE, ZE, OE, UE under the same rules.
    // DE has no host flag with FZ clear.
    void mxcsr_take_host_status() {
#if defined(__aarch64__)
        if (sse_exact_flags) return;
        u64 fpsr;
        asm volatile("mrs %0, fpsr" : "=r"(fpsr));
        mxcsr |= static_cast<u32>((fpsr & 1u) | ((fpsr & 0xeu) << 1));
        asm volatile("msr fpsr, xzr");
#endif
    }

    void mxcsr_drop_host_status() {
#if defined(__aarch64__)
        if (!sse_exact_flags) asm volatile("msr fpsr, xzr");
#endif
    }
    void native_sample_sse_mode();
    struct native_debug_counts {
        u64 para_compiles, para_entries, para_cells;
        u64 submitted, completed, adopted, compiles, entries_native, entries_ci;
        u64 baseline_compiles, baseline_rejects, baseline_publish_failures;
        std::string baseline_last_error;
        u64 indexed_ci_resumes, indexed_ci_resume_misses;
        u64 copied_continuations, copied_continuation_builds;
        u64 guard_copied_resumes;
        u64 fpu_demotions;
        u64 guard_rebound_resumes;
        u64 guard_sibling_jumps;
        u64 deferred_fetch_arms, deferred_continuations, x87_exact_arms, simd_exact_calls;
        u64 baseline_cold_islands;
        u64 p6simd_cells;
        u64 v128_cells;
        u64 sse_runs, sse_run_cells;
        u64 sse_run_fallbacks;
        u64 sse_exact_promotions;
        u64 sse_cold_exits;
        u64 checked_memory_promotions, raw_write_promotions, checked_demotions, checked_repromotions;
        u64 p6_helper_cells;
        u64 para_helper_cells;
        u64 x87inline_cells, ccall_cells;
        u64 x87_wide_compiles;
        u64 div[6]; // DIV8, IDIV8, DIV16, IDIV16, DIV32, IDIV32
        bool helper_profile_available{};
        u64 boundary_calls{}, service_calls{};
        u64 resolver_yield_exits{};
    };
#if defined(PC_CI_RUNTIME_PROFILES)
    u64 div_census_ci[6]{};
    bool ci_division_census_enabled{};
#endif
    native_debug_counts native_debug() const;
    u64 native_entry_layout_errors() const;
    struct native_compile_counts {
        u64 compile_ns_total, gameplay_compile_ns, compiles, gameplay_compiles;
        bool gameplay_compile_valid, async;
        u64 baseline_attempts{}, baseline_attempt_ns{}, baseline_compiles{};
        u64 baseline_rejects{}, baseline_publish_failures{};
        u64 gameplay_baseline_attempts{}, gameplay_baseline_attempt_ns{};
        u64 gameplay_baseline_compiles{}, gameplay_baseline_rejects{};
        u64 gameplay_baseline_publish_failures{};
        u64 quick_compiles{}, quick_compile_ns{}, upgrade_compiles{}, upgrade_compile_ns{};
        u64 upgrades_adopted{}, upgrades_discarded{};
        u64 upgrade_ring_pushes{};
        u64 baseline_cs_pinned{};
        u64 mir_cs_pinned{};
        u64 baseline_sse_twins{};
        u64 baseline_host_conditions{};
    };
    native_compile_counts native_compile_debug() const;
    native_policy_snapshot native_policy_debug() const;
    static constexpr u64 NSM_FLAT0 = 1ull;
    static constexpr u64 NSM_FLATW0 = 1ull << 6;
    static constexpr u64 NSM_SS32 = 1ull << 12; // SS.db: 32-bit stack
    static constexpr u64 NSM_CS4G = 1ull << 13;
    static constexpr u64 NSM_PG = 1ull << 14; // CR0.PG
    static constexpr u64 NSM_AC_OFF = 1ull << 15; // #AC cannot fire: !(CR0.AM && F.AC && CPL==3)
    // Expand-down: base 0, D/B set, valid strictly above the limit up to 4G. Win9x runs kernel32
    // thunk code at CPL3 on this shape of SS/DS: base 0, tiny limit.
    static constexpr u64 NSM_ED0 = 1ull << 16;
    static constexpr u64 NSM_EDW0 = 1ull << 22;
    static constexpr u64 NSM_FPU_OK = 1ull << 28; // !(CR0.TS || CR0.EM): x87 executes, no #NM
    static constexpr u64 NSM_FP32 = 1ull << 29; // all exceptions masked, PC=24
    static constexpr u64 NSM_FP64 = 1ull << 30; // all exceptions masked, PC=53 or PC=64
    static constexpr u64 NSM_FP_MASKED = 1ull << 31; // all x87 exceptions masked
    static constexpr u64 NSM_HOST_MMU = 1ull << 32;
    static constexpr u64 NSM_EL1_DIRECT = NSM_HOST_MMU << 1;
    // Protected, non-V86: x87 FIP/FDP are offsets, not real/V86 linear images.
    static constexpr u64 NSM_PROT_NOT_V86 = NSM_EL1_DIRECT << 1;
    // Original MMX rejects an operand-size override.
    static constexpr u64 NSM_CS32 = NSM_PROT_NOT_V86 << 1;
    static constexpr u64 NSM_SEG0 = NSM_CS32 << 1;
    static constexpr u64 NSM_SEGW0 = NSM_SEG0 << 6; // CLI/STI permission.
    static constexpr u64 NSM_IOPL_OK = NSM_SEGW0 << 6;
    // Win9x reloads FS, the TIB, and GS on every ring transition.
    static constexpr u64 NSM_FS_GS_SEGMENTS =
        ((NSM_FLAT0 | NSM_FLATW0 | NSM_ED0 | NSM_EDW0 | NSM_SEG0 | NSM_SEGW0) << SEG_FS) |
        ((NSM_FLAT0 | NSM_FLATW0 | NSM_ED0 | NSM_EDW0 | NSM_SEG0 | NSM_SEGW0) << SEG_GS);
    static constexpr u64 NSM_X87_NARROW = NSM_IOPL_OK << 1;
    static constexpr u64 NSM_X87_WIDE = NSM_X87_NARROW << 1;
    static constexpr u64 NSM_WRITE_LOAD_PROVES_WRITE = NSM_X87_WIDE << 1;
    static constexpr u64 NSM_SS16 = NSM_WRITE_LOAD_PROVES_WRITE << 1;
#if defined(EMUSYNE_X64_PARA)
    static constexpr u64 NSM_SSE_NATIVE = NSM_SS16 << 1;
    // CR4.TSD permission.
    static constexpr u64 NSM_RDTSC = NSM_SSE_NATIVE << 1;
    static constexpr u64 NSM_CS_PIN0 = NSM_RDTSC << 1;
#else
    static constexpr u64 NSM_CS_PIN0 = NSM_SS16 << 1;
#endif
    static constexpr u64 NSM_CS_PIN1 = NSM_CS_PIN0 << 1;
    static constexpr u64 NSM_CS_PIN2 = NSM_CS_PIN1 << 1;
    static constexpr u64 NSM_CS_PIN_MASK = NSM_CS_PIN0 | NSM_CS_PIN1 | NSM_CS_PIN2;
    static constexpr u64 NSM_CAPABILITIES = (NSM_CS_PIN2 << 1) - 1;
    static constexpr u64 NSM_UNADOPTED = 1ull << 63;
    u64 native_state_mask{NSM_UNADOPTED};
    std::vector<decoded_block *> native_fpu_demoted{};
    void native_restore_fpu_demoted();
    u64 native_link_mode_key{};
#if defined(PC_CI_RUNTIME_PROFILES) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    std::unique_ptr<aperture_profile> aperture_state_profile;
    void note_aperture_profile() {
        if (aperture_state_profile)
            aperture_state_profile->select(!native_host_dispatch_aperture ? 0 :
                native_host_dispatch_user_key_valid ? 1 : 2);
    }
#endif
    u32 native_f32_scratch{};
    u64 native_f64_scratch{};
    bool native_real_mode_raw{true};
#if defined(EMUSYNE_X64_PARA)
    bool native_para_first_execution{}; // Both images are aligned for FXSAVE64/FXRSTOR64.
    alignas(16) u8 native_host_x87_guest[512]{};
    alignas(16) u8 native_host_x87_ambient[512]{};
    bool native_host_x87_enabled{};
    bool native_host_x87_dirty{};
    bool native_fault_x87_resume_live{};
    bool native_host_x87_prepare() {
        if (!fpu.pack_host_x87(native_host_x87_guest, true)) return false;
        if constexpr (traits::isa_sse) {
            std::memcpy(native_host_x87_guest + 160, xmm, sizeof(xmm));
            std::memcpy(native_host_x87_guest + 24, &mxcsr, sizeof(mxcsr));
        }
        native_host_x87_dirty = true;
        return true;
    }

    bool native_host_x87_commit() {
        if (!native_host_x87_dirty) return true;
        native_host_x87_dirty = false;
        if constexpr (traits::isa_sse) {
            std::memcpy(xmm, native_host_x87_guest + 160, sizeof(xmm));
            std::memcpy(&mxcsr, native_host_x87_guest + 24, sizeof(mxcsr));
        }
        const bool unpacked = fpu.unpack_host_x87(native_host_x87_guest);
        if (host_fp_errors && ((fpu.cw & 0x3f) != 0x3f || (mxcsr & 0x1f80) != 0x1f80)) {
            native_note_unmasked_fp();
            if (fpu.pending()) native_guest_x87_pointers(native_host_x87_guest);
        }
        return unpacked;
    }

    [[gnu::cold]] void native_guest_x87_pointers(const u8 *image) {
        u16 fop;
        u64 fip, fdp;
        std::memcpy(&fop, image + 6, 2);
        std::memcpy(&fip, image + 8, 8);
        std::memcpy(&fdp, image + 16, 8);
        native_fault_site_info site;
        if (!native_fault_site_lookup(fip, site)) return;
        fpu.opcode = static_cast<u16>(fop & 0x7ff);
        fpu.ins_sel = regs.CS;
        fpu.ins_off = site.guest_eip;
#if defined(PC_PARA_VIEWS)
        if (site.x87_data_seg >= 0 && host_zero_base) {
            const u32 seg = static_cast<u32>(site.x87_data_seg);
            fpu.data_off = static_cast<u32>(fdp) - segd[seg].base;
            fpu.data_sel = seg == SEG_ES ? regs.ES : seg == SEG_CS ? regs.CS : seg == SEG_SS                                    ? regs.SS
                         : seg == SEG_DS                                    ? regs.DS : seg == SEG_FS                                    ? regs.FS : regs.GS;
        }
#else
#endif
    }

    [[gnu::cold]] void native_note_unmasked_fp() {
        static std::atomic<u64> seen[64]{};
        const u32 x87 = fpu.cw & 0x3f, sse = (mxcsr >> 7) & 0x3f;
        const u64 bit = u64{1} << sse;
        if ((seen[x87].load(std::memory_order_relaxed) & bit) ||
            (seen[x87].fetch_or(bit, std::memory_order_relaxed) & bit)) return;
        fprintf(stderr, "[para-fp] unmasked cw=%04x mxcsr=%08x at eip=%08x\n", fpu.cw, mxcsr, regs.EIP);
    }
#endif
    u8 *native_rmw_direct_host{};
    bool native_bail_once{};
    bool native_sse_cold_exit{};
    bool native_force_checked_ci_once{};
    void *native_checked_write_pending{};
    u16 native_fault_cell_end{};
    bool native_fault_cell_ip16{}, native_source_exit_pending{}, native_source_exit_ip16{};
    bool native_fault_cell_c1_clear{}, native_source_exit_c1_clear{};
    u32 native_fault_cell_next{}, native_fault_cell_charge{};
    u32 native_source_exit_next{}, native_source_exit_charge{};
    u64 native_source_exit_pc{};
    struct native_store_promotion_entry { void *artifact{}; u32 cell{UINT32_MAX}; };
    std::array<native_store_promotion_entry, 16> native_store_promotion{};
    u32 native_store_promotion_count{};
    void native_drain_store_promotions() {
        const u32 count = native_store_promotion_count;
        native_store_promotion_count = 0;
        for (u32 n = 0; n < count; ++n)
            native_promote_checked_write(native_store_promotion[n].artifact,
                                         native_store_promotion[n].cell);
    }
    decoded_block *native_checked_write_site_owner{};
    u32 native_checked_write_pending_cell{UINT32_MAX};
    void *native_checked_memory_pending{};
    decoded_block *native_checked_memory_site_owner{};
    u32 native_checked_memory_site_cell{UINT32_MAX};
    u64 native_checked_write_bails{};
    u64 native_checked_write_owner_exact{};
    u64 native_checked_write_owner_active{};
    u64 native_checked_write_owner_missing{};
    u64 native_checked_write_land_pending{};
    u64 native_checked_write_land_missing{};
    u64 native_code_write_ci_resume_armed{};
    u64 native_code_write_ci_resume_consumed{};
    u64 native_code_write_ci_resume_rejected{};
    u64 native_code_write_ci_resume_missing_owner{};
    u64 native_code_write_ci_resume_self_write{};
    u64 native_code_write_ci_resume_bad_contract{};
    u64 native_checked_memory_bails{};
    u64 native_checked_memory_owner_exact{};
    u64 native_checked_memory_owner_hardlink{};
    u64 native_checked_memory_owner_active{};
    u64 native_checked_memory_owner_missing{};
    u64 native_checked_memory_land_pending{};
    u64 native_checked_memory_land_missing{};
    u64 native_memory_reflect_ci_resume_armed{};
    u64 native_memory_reflect_ci_resume_consumed{};
    u64 native_memory_reflect_ci_resume_rejected{};
    i8 native_top_adjust{};
    void begin_mmx() {
        const bool was_wide = fpu.native_wide_mask != 0;
        fpu.begin_mmx();
        if (was_wide) [[unlikely]]
            native_state_mask = (native_state_mask & ~NSM_X87_NARROW) | NSM_X87_WIDE;
    }

    [[nodiscard]] u64 mmx_get(u32 p) {
        begin_mmx();
        return fpu.mmx[p & 7];
    }

    void mmx_set(u32 p, u64 value) {
        begin_mmx();
        fpu.mmx[p & 7] = value;
#if defined(EMUSYNE_X64_PARA)
        if (X87::core::host_simd_semantics(fpu.mode)) fpu.mmx_raw_mask |= static_cast<u8>(1u << (p & 7));
#endif
    }

    [[nodiscard]] u64 native_capability_compute() const {
        u64 m = 0;
        for (u32 s = 0; s < 6; s++) {
            if (segd[s].flat) m |= NSM_FLAT0 << s;
            if (segd[s].flat_write) m |= NSM_FLATW0 << s;
            if (segd[s].valid && segd[s].ed && segd[s].base == 0 && segd[s].db) {
                m |= NSM_ED0 << s;
                if (segd[s].wr) m |= NSM_EDW0 << s;
            }
            if (segd[s].valid && !segd[s].ed) {
                m |= NSM_SEG0 << s;
                if (segd[s].wr) m |= NSM_SEGW0 << s;
            }
        }
        if (segd[SEG_SS].db) m |= NSM_SS32;
        else m |= NSM_SS16;
        if (segd[SEG_CS].limit == 0xFFFF'FFFFu) m |= NSM_CS4G;
        m |= native_cs_pin_bit();
        if (regs.CR0 & 0x80000000u) m |= NSM_PG;
        if (!(traits::isa486 && (regs.CR0 & 0x00040000u) && regs.F.AC && cpl() == 3))
            m |= NSM_AC_OFF;
#if defined(PC_CI_RAW_ONLY)
        m |= NSM_HOST_MMU;
#else
        m |= NSM_HOST_MMU;
#endif
#if defined(PC_CI_SUPERVISOR_WINDOWS)
        if (access_cpl_active() || (cpl() != 3 && !host_mmu_supervisor_windows()))
            m &= ~NSM_HOST_MMU;
#endif
#if defined(PC_PARA_VIEWS)
        if (!host_mmu_para_window && !host_mmu_para_zero) m &= ~NSM_HOST_MMU;
#endif
        if (native_el1_direct_read_want) m |= NSM_EL1_DIRECT;
        if (host_mmu_write_load_proves_write)
            m |= NSM_WRITE_LOAD_PROVES_WRITE;
        if ((regs.CR0 & 1) && !regs.F.VM) m |= NSM_PROT_NOT_V86;
        if (segd[SEG_CS].db) m |= NSM_CS32;
        if (iopl_ok()) m |= NSM_IOPL_OK;
        if (fpu.native_wide_mask == 0) m |= NSM_X87_NARROW;
        else m |= NSM_X87_WIDE;
        if (!(regs.CR0 & 0x0Cu)) m |= NSM_FPU_OK;
#if defined(EMUSYNE_X64_PARA)
        if (!(regs.CR4 & 4) || !(regs.CR0 & 1) || cpl() == 0) m |= NSM_RDTSC;
        if constexpr (traits::isa_sse)
            if ((regs.CR4 & (1u << 9)) && (host_fp_errors || (mxcsr & 0x1f80) == 0x1f80))
                m |= NSM_SSE_NATIVE;
#endif
        if ((fpu.cw & 0x3F) == 0x3F) {
            m |= NSM_FP_MASKED;
            if (fpu.native_precision == X87::core::NATIVE_MIXED) {
                switch ((fpu.cw >> 8) & 3) {
                    case 0: m |= NSM_FP32; break;
                    case 2: case 3: m |= NSM_FP64; break;
                    default: break; // reserved PC encoding
                }
            }
        }
        return m;
    }

    [[nodiscard]] u64 native_mask_compute() const {
        return ((~native_capability_compute()) & NSM_CAPABILITIES) | NSM_UNADOPTED;
    }

    [[nodiscard]] u64 native_x87_control_admission_class(u64 mask) const {
        const u64 relevant = fpu.native_precision == X87::core::NATIVE_MIXED
            ? NSM_FP_MASKED | NSM_FP32 | NSM_FP64
            : NSM_FP_MASKED;
        return mask & relevant;
    }
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    static constexpr u64 NSM_DISPATCH_VOLATILE =
        NSM_FPU_OK | NSM_FP32 | NSM_FP64 | NSM_FP_MASKED | NSM_IOPL_OK |
        NSM_X87_NARROW | NSM_X87_WIDE
#if !defined(__aarch64__)
        | NSM_FS_GS_SEGMENTS
#endif
        ;
    [[nodiscard]] u64 native_host_dispatch_stable_key(u64 mask) const {
        return mask & ~NSM_DISPATCH_VOLATILE;
    }

    [[nodiscard]] bool native_host_dispatch_prepare_user_bank() {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        // RF must be retired by the first completed instruction.
        if (regs.F.RF) return false;
        if (native_host_dispatch_seen_keys) {
            if (native_host_dispatch_user_key_valid) {
                native_host_dispatch_seen_count[native_host_dispatch_active_bank]++;
                return true;
            }
            if (!native_host_dispatch_kernel_hot) return false;
        }
        const u64 stable = native_host_dispatch_stable_key(native_mask_compute());
        const u8 mode = cached_block_mode();
        const bool segmented = native_host_dispatch_segmented_hot && native_host_dispatch_kernel_hot &&
            (mode & 6u) == 2u && !segd[SEG_CS].flat && !native_cs_pinned_hot();
        const bool user = (mode & 0x1Eu) == 0x1Au && !segmented; // protected, !VM86, CPL3
#if defined(PC_CI_SUPERVISOR_WINDOWS)
        const bool kernel = native_host_dispatch_kernel_hot && (mode & 0x1fu) == 3;
        const bool real = native_host_dispatch_kernel_hot && !(mode & 2u);
        const bool eligible = user || kernel || real || segmented;
#else
        // The Xbox runs only at ring 0.
        const bool kernel = native_host_dispatch_kernel_hot && (mode & 0x1fu) == 3;
        const bool real = false;
        const bool eligible = user || kernel || segmented;
#endif
        if (!eligible ||
            !physical_block_cache_enabled ||
            (!segd[SEG_CS].flat && !native_cs_pinned_hot() && !real && !segmented) ||
            (!(regs.CR0 & 0x80000000u) && !real) ||
            !native_host_dispatch_context_aperture ||
            !host_mmu_physical_page) {
            if (code_write_census && segmented) [[unlikely]] note_publish_refusal(9);
            return false;
        }

        if (!native_host_dispatch_seen_keys) {
            for (u8 b = 0; b < NATIVE_HOST_DISPATCH_BANKS; ++b) {
                native_host_dispatch_seen_key[b] = ~0ull;
                native_host_dispatch_seen_mode[b] = 0xFF;
            }
            native_host_dispatch_seen_keys = NATIVE_HOST_DISPATCH_BANKS;
        }
        const u8 shared_end = native_host_dispatch_segmented_hot ?
            NATIVE_HOST_DISPATCH_SEGMENTED_BANK : NATIVE_HOST_DISPATCH_BANKS;
        const auto rekey = [&](u8 victim) {
            const bool idle = native_host_dispatch_tick_clock - native_host_dispatch_bank_tick[victim] >=
                NATIVE_HOST_DISPATCH_REKEY_IDLE;
            if (!idle) {
                if (native_host_dispatch_contender_key != stable ||
                    native_host_dispatch_contender_victim_tick != native_host_dispatch_bank_tick[victim]) {
                    native_host_dispatch_contender_key = stable;
                    native_host_dispatch_contender_victim_tick = native_host_dispatch_bank_tick[victim];
                    native_host_dispatch_contender_refusals = 0;
                }
                if (++native_host_dispatch_contender_refusals < NATIVE_HOST_DISPATCH_REKEY_DEMAND)
                    return false;
            }
            if (!host_dispatch_invalidate_bank || !host_dispatch_invalidate_bank(bus_ptr, victim))
                return false;
            native_host_dispatch_rekeys++;
            return true;
        };
        u8 bank = 0;
        if (user) {
            if (native_host_dispatch_seen_key[0] != ~0ull && !rekey(0)) return false;
        } else if (segmented) {
            bank = NATIVE_HOST_DISPATCH_SEGMENTED_BANK;
            if (native_host_dispatch_seen_key[bank] != ~0ull) {
                if (code_write_census) [[unlikely]] note_publish_refusal(10);
                return false;
            }
        } else {
            for (u8 b = 1; b < shared_end && !bank; b++)
                if (native_host_dispatch_seen_key[b] == ~0ull) bank = b;
            if (!bank) {
                bank = 1;
                for (u8 b = 2; b < shared_end; b++)
                    if (native_host_dispatch_bank_tick[b] < native_host_dispatch_bank_tick[bank])
                        bank = b;
                if (!rekey(bank)) return false;
            }
        }
        native_host_dispatch_bank_tick[bank] = native_host_dispatch_tick_clock;
        native_host_dispatch_seen_key[bank] = segmented ? NATIVE_HOST_DISPATCH_SEGMENTED_KEY : stable;
        native_host_dispatch_seen_mode[bank] = segmented ? 0xFF : mode;
        native_host_dispatch_seen_count[bank] = 1;
        if (code_write_census && segmented) [[unlikely]] note_publish_refusal(11);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (native_stats_log)
            fprintf(stderr, "[x86-host-dispatch-hot] bank=%u mode=%02x key=%016llx\n",
                    static_cast<u32>(bank),
                    static_cast<u32>(mode),
                    static_cast<unsigned long long>(stable));
#endif
        native_host_dispatch_state_key = stable;
        native_host_dispatch_mode = mode;
        native_host_dispatch_active_bank = bank;
        native_host_dispatch_user_key_valid = true;
        native_host_dispatch_aperture = static_cast<u8 *>(native_host_dispatch_context_aperture) +
            static_cast<u64>(bank) * NATIVE_HOST_DISPATCH_BANK_BYTES;
#if defined(PC_CI_RUNTIME_PROFILES)
        note_aperture_profile();
#endif
        return true;
#else
        if (native_host_dispatch_aperture && native_host_dispatch_user_key_valid) {
            native_host_dispatch_seen_count[native_host_dispatch_active_bank]++;
            return true;
        }
        const u64 stable = native_host_dispatch_stable_key(native_mask_compute());
        const u8 mode = cached_block_mode();
        const bool user = (mode & 0x1Eu) == 0x1Au; // protected, !VM86, CPL3
        if (!user || !native_host_dispatch_context_aperture) return false;
        u8 seen = 0;
        for (; seen < native_host_dispatch_seen_keys; seen++)
            if (native_host_dispatch_seen_key[seen] == stable &&
                native_host_dispatch_seen_mode[seen] == mode)
                break;
        if (seen < native_host_dispatch_seen_keys) {
            native_host_dispatch_seen_count[seen]++;
        } else if (seen < NATIVE_HOST_DISPATCH_BANKS) {
            native_host_dispatch_seen_key[seen] = stable;
            native_host_dispatch_seen_mode[seen] = mode;
            native_host_dispatch_seen_count[seen] = 1;
            native_host_dispatch_seen_keys++;
            fprintf(stderr, "[x86-host-dispatch-key] bank=%u mode=%02x key=%016llx\n",
                    static_cast<u32>(seen), static_cast<u32>(mode),
                    static_cast<unsigned long long>(stable));
        } else {
            native_host_dispatch_aperture = nullptr;
            return false;
        }
        native_host_dispatch_state_key = stable;
        native_host_dispatch_mode = mode;
        native_host_dispatch_active_bank = seen;
        native_host_dispatch_user_key_valid = true;
        native_host_dispatch_aperture = static_cast<u8 *>(native_host_dispatch_context_aperture) +
            static_cast<u64>(seen) * NATIVE_HOST_DISPATCH_BANK_BYTES;
        return true;
#endif
    }
#endif
    [[nodiscard]] u64 native_mask_expected(u64 raw) const {
        u64 next = raw;
        return next;
    }

    [[nodiscard]] u64 native_mask_expected() const {
        return native_mask_expected(native_mask_compute());
    }

    [[nodiscard]] u8 host_mmu_access_key() const {
        if (!(regs.CR0 & 0x80000000u)) return 3;
        return cpl() == 3 ? 0 : (regs.CR0 & 0x10000u) ? 1 : 2;
    }
    u8 host_mmu_active_access_key{255};
    void native_mask_refresh() {
        native_sync_ts();
        host_mmu_refresh_windows();
        if (host_mmu_flush && !host_mmu_supervisor_windows()) {
            const u8 key = host_mmu_access_key();
            if (key != host_mmu_active_access_key) {
                host_mmu_active_access_key = key;
                invalidate_stack_cache();
                host_mmu_flush(bus_ptr);
                virtual_end() = true;
            }
        }
        const u8 mode = cached_block_mode();
        native_link_mode_key = static_cast<u32>(regs.CS) | (static_cast<u32>(mode) << 16) |
                               (static_cast<u64>(segd[SEG_CS].base) << 32);
        if (native_cs_limit_pin_enabled && native_cs_pin_generation < 3 && native_cs_pin_shape()) {
            if (native_cs_limit_pin == 0xFFFF'FFFFu) native_cs_limit_pin = segd[SEG_CS].limit;
            else if (segd[SEG_CS].limit < native_cs_limit_pin) {
                native_cs_limit_pin = segd[SEG_CS].limit;
                ++native_cs_pin_generation;
            }
        }
        const u64 raw = native_mask_compute();
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        const u64 next = native_mask_expected(raw);
#else
        const u64 next = raw;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if constexpr (host_dispatch) {
            const u64 stable = native_host_dispatch_stable_key(raw);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            const bool available =
                native_host_dispatch_slow_aperture && native_host_dispatch_fallback;
            u8 bank = 0;
            const u8 qualified = native_host_dispatch_kernel_hot ? native_host_dispatch_seen_keys :
                std::min<u8>(native_host_dispatch_seen_keys, 1);
            const bool segmented_state = native_host_dispatch_segmented_hot && (regs.CR0 & 1u) &&
                !regs.F.VM && !segd[SEG_CS].flat && !native_cs_pinned_hot();
            if (segmented_state)
                bank = native_host_dispatch_seen_key[NATIVE_HOST_DISPATCH_SEGMENTED_BANK] ==
                        NATIVE_HOST_DISPATCH_SEGMENTED_KEY ? NATIVE_HOST_DISPATCH_SEGMENTED_BANK : qualified;
            else
                for (; bank < qualified; ++bank)
                    if (native_host_dispatch_seen_key[bank] == stable &&
                        native_host_dispatch_seen_mode[bank] == mode) break;
            const bool hot = available && physical_block_cache_enabled &&
                (segd[SEG_CS].flat || native_cs_pinned_hot() || !(regs.CR0 & 1u) ||
                 (native_host_dispatch_segmented_hot && !regs.F.VM)) &&
                !regs.F.RF &&
                host_mmu_physical_page &&
                native_host_dispatch_context_aperture &&
                bank < qualified;
            ++native_host_dispatch_tick_clock;
            if (hot) native_host_dispatch_bank_tick[bank] = native_host_dispatch_tick_clock;
            const bool selected_hot = hot && !dynamic_break_pending;
            native_host_dispatch_active_bank = selected_hot
                ? bank : NATIVE_HOST_DISPATCH_SLOW_BANK;
            native_host_dispatch_user_key_valid = selected_hot;
            native_host_dispatch_aperture = selected_hot
                ? static_cast<u8 *>(native_host_dispatch_context_aperture) +
                    static_cast<u64>(bank) * NATIVE_HOST_DISPATCH_BANK_BYTES
                : available
                    ? native_host_dispatch_slow_aperture : nullptr;
#if defined(X86_SLOW_PROFILE)
            slow_counts = nullptr;
            if (slow_census && hot) slow_counts = slow_census->hot_counts.data();
            if (slow_census && available && !hot) {
                const u32 reason = !physical_block_cache_enabled ? 0 :
                    !segd[SEG_CS].flat && !native_cs_pinned_hot() ? 1 :
                    regs.F.RF                                                                                      ? 2 : !host_mmu_physical_page                                                                        ? 3 :
                    !native_host_dispatch_context_aperture                                                         ? 4 : !native_host_dispatch_seen_keys                                                                ? 5 :
                    native_host_dispatch_seen_key[0] != stable                                                     ? 6 :
                    native_host_dispatch_seen_mode[0] != mode                                                      ? 7 : 8;
                slow_counts = slow_census->select_key(reason, mode,
                    native_host_dispatch_seen_keys ? native_host_dispatch_seen_mode[0] : 255,
                    native_host_dispatch_seen_keys ? native_host_dispatch_seen_key[0] : 0, stable);
            }
#endif
#else
            const bool user = (mode & 0x1Eu) == 0x1Au; // protected, !VM86, CPL3
            u8 bank = 0;
            if (user)
                for (; bank < native_host_dispatch_seen_keys; bank++)
                    if (native_host_dispatch_seen_key[bank] == stable &&
                        native_host_dispatch_seen_mode[bank] == mode)
                        break;
            const bool match = user && native_host_dispatch_context_aperture &&
                bank < native_host_dispatch_seen_keys;
            native_host_dispatch_active_bank = match ? bank : 0;
            native_host_dispatch_aperture = match
                ? static_cast<u8 *>(native_host_dispatch_context_aperture) +
                      static_cast<u64>(bank) * NATIVE_HOST_DISPATCH_BANK_BYTES
                : nullptr;
#endif
        }
#endif
        native_state_mask = next;
        if (!native_fpu_demoted.empty() && !(next & NSM_FPU_OK)) native_restore_fpu_demoted();
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#if defined(PC_CI_RUNTIME_PROFILES)
        if constexpr (hot_slow) note_aperture_profile();
#endif
#endif
    }
    void native_finish_host_mmu_bail();
private:
    bool native_el1_direct_read_want{};
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    void configure_state_trace(const state_trace_config &options);
    void close_state_trace();
    FILE *trace_hash_file{};
    u64 trace_hash{1469598103934665603ull}, trace_blocks{};
    void trace_note(u64 master_cycles, i64 next_event, u64 fallback_deadline);
    void native_trace_prev_artifact(FILE *file) const;
    FILE *fault_log_file{};
    u64 fault_log_count{};
    void fault_note(u8 vector, u32 err, u32 cr2, bool have_cr2);
    FILE *interrupt_log_file{};
    u64 interrupt_log_count{};
    void interrupt_note(u8 vector, bool nmi);
#endif
    void native_attach(decoded_block &block);
    void native_detach(decoded_block &block);

    void native_publish_dispatch(decoded_block &block);
    void *native_rebind_precision(decoded_block &block, bool hot_start);
    void native_promote_checked_write(void *artifact, u32 cell);
    [[nodiscard]] static constexpr bool string_opcode(u8 op) { // one-byte map only
        return (op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF) ||
               (op >= 0x6C && op <= 0x6F);
    }
    [[nodiscard]] bool native_artifact_cell_is_string(void *artifact, u32 ci_cell) const;
#if defined(PC_CI_ONE_WINDOW)
    [[nodiscard]] bool native_artifact_cell_writes(void *artifact, u32 ci_cell, u32 linear) const;
#endif
    enum class promoted_site : u8 { write, memory, sse_exact, raw };
    void native_promote_checked_site(void *artifact, u32 cell, bool reads) {
        native_promote_site(artifact, cell, reads ? promoted_site::memory : promoted_site::write);
    }
    void native_promote_site(void *artifact, u32 cell, promoted_site kind);
    void native_queue_checked_demotion(u64 host_pc);
    void native_drain_checked_demotions();
    enum renote_role : u8 { renote_chain_link, renote_chain_close, renote_cycle_partner };
    void native_renote_wait_link(decoded_block &link, renote_role role);
    void native_note_sse_cold_exit(void *artifact, u32 cell);
    void native_promote_checked_memory_site(decoded_block &block, u32 cell);
    void native_promote_checked_memory(void *artifact);
    bool native_prepare_compiler_layout();
    bool native_try_install_baseline(decoded_block &block, void *artifact, u32 heat);
    void *native_build_copied(decoded_block &block, void *like, u32 heat,
                              u32 checked_write_cell = UINT32_MAX);
    void *native_copied_continuation(decoded_block &owner, u32 cell, bool code_write = false);
    void native_deferred_fetch(decoded_cell &cell, u32 prefix, u32 guest_eip,
                               decoded_block *owner, u32 index);
    void materialize_deferred_fetch(decoded_block &block, decoded_cell &cell);
    void native_x87_exact(decoded_cell &cell, u32 prefix, u32 guest_eip, u64 operand,
                          u32 bytes);
    void native_simd_exact(decoded_cell &cell, u32 prefix, u32 guest_eip, u64 operand,
                           u64 operand_high, u32 bytes);
    void native_note_entry(decoded_block &block);
    void native_service_compilation();
    void native_reset_measurement_segment();
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_CI_NATIVE_CCALL_PROFILE) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    void native_sample_compile_frame();
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    void native_begin_compile_frame();
    void native_pause_compile_frame();
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    void native_sample_admission_frame();
#endif
    decoded_block *native_chain(decoded_block *block);
    template<bool Published>
    decoded_block *native_chain_impl(decoded_block *block,
                                                         void *entry);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    decoded_block *native_published_chain(void *entry) requires(hot_slow);
    decoded_block *native_resume_chain(decoded_block *owner, void *entry) requires(hot_slow);
#endif
    u32 native_exec_cell(decoded_cell *cell, u32 index, bool para = false);
    u32 stack_cache_linear_page{0xFFFF'FFFFu};
    const u8 *stack_cache_read_page{};
    u8 *stack_cache_write_page{};

    struct instruction_context {
        u32 start_eip{};
        u32 start_cs_base{};
        u32 start_cr0{};
        u32 start_cr3{};
        u16 start_cs{};
        bool start_cs32{};
        bool start_if{};
        bool entered_with_shadow{};
        bool clear_rf_after{};
    };

    void begin_cached_block();
    void end_cached_block();
    void discard_cached_block();
    void compile_pending_cached_block();
    static constexpr u32 configured_block_instruction_limit = 256;
    u32 cached_decode_instruction_limit{64};
    u32 cached_decode_source_limit{2};
    u32 cached_decode_cycle_divisor{2200};
    u32 cached_decode_cycle_limit{};
    u64 cached_decode_clock_hz{};
    bool cached_decode_duration_explicit{};
    bool cached_decode_instruction_explicit{};
    bool cached_decode_cfg_enabled{true};
    enum class cached_decode_stop : u8 { natural, instructions, cycles, source_pages, deferred, count };
    std::array<u64, static_cast<size_t>(cached_decode_stop::count)> cached_decode_stops{};
    void finalize_cached_block(decoded_block &block, bool first_build);
    [[nodiscard]] bool compile_cached_block(
        decoded_block &block, u32 start_eip,
        u32 validated_linear_page, u32 validated_physical_page,
        const decoded_cell_build *resolved_tail = nullptr);
    [[nodiscard]] bool decode_cached_instruction(
        u32 instruction_eip, decoded_cell_build &cell,
        u32 validated_linear_page, u32 validated_physical_page,
        std::array<u32, 15> &physical_bytes, std::array<u8, 15> &code_bytes,
        bool speculative);
    template<class ReadCode>
    [[nodiscard]] bool decode_cached_instruction_bytes(u32 instruction_linear,
                                                       decoded_cell_build &cell,
                                                       ReadCode &&read_code);
    [[nodiscard]] bool decode_region_instruction(
        u32 instruction_eip, decoded_cell_build &cell, const region::snapshot &source,
        std::array<u32, 15> &physical_bytes, std::array<u8, 15> &code_bytes);
    struct wait_path;
    using wait_code = std::map<u32, decoded_region_instruction>;
    [[nodiscard]] bool follow_wait_instruction(const decoded_cell_build &cell, wait_path &path, u32 &taken, bool &forks);
    [[nodiscard]] const decoded_region_instruction *wait_instruction(u32 pc, wait_code &code);
    [[nodiscard]] u32 wait_call_cost(u32 head, u32 closing, wait_code &code);
    void note_wait_calls(decoded_region &region);
    [[nodiscard]] decoded_region discover_cached_region(
        u32 start_eip, const region::snapshot &source, region::limits budget,
        const std::vector<u32> &excluded = {});
    [[nodiscard]] std::vector<region::snapshot_page> snapshot_cached_region(
        u32 validated_linear_page, u32 validated_physical_page) const;
    [[nodiscard]] bool compile_cached_region_cells(decoded_block &block, decoded_region &&region);
    [[nodiscard]] bool native_region_supported(const decoded_region &region) const;
    struct region_wait_loop {
        std::vector<u32> pcs;
        bool window{}; // an interrupt window, STI ... CLI
    };
    [[nodiscard]] std::vector<u32> native_region_wait_heads(const decoded_region &region, bool chains,
                                                            std::vector<region_wait_loop> *loops = nullptr);
    std::vector<region_wait_loop> native_region_wait_laps(decoded_region &region,
                                                          const std::vector<region_wait_loop> &loops, bool mark);
    [[nodiscard]] bool native_para_regions() const;
    [[nodiscard]] bool native_region_admits_cell(const decoded_cell &cell) const;
    static constexpr u32 para_region_instruction_limit = 512, para_region_block_limit = 128;
    template<bool Conditional, bool PublishEip = false>
    X86_PRESERVE_NONE static void cached_region_edge(core *cpu, decoded_cell *cell);
    [[nodiscard]] u8 cached_block_mode() const;
    [[nodiscard]] u32 cached_block_slot_hash(u32 physical, u8 mode) const;
    bool note_cached_block_entry(decoded_block &block);
#if defined(PC_CI_RUNTIME_PROFILES)
    [[gnu::always_inline]] void note_cached_entry_profile(decoded_block &block) {
        if (ci_profile) [[unlikely]] ci_profile->block_entries++;

        if (block_hotness_enabled && block.hotness != ~0u) block.hotness++;
        if (block_hotness_profile) [[unlikely]] enter_block_onehit_interval(block);
    }
#endif

    [[nodiscard]] bool cached_block_fetch_proven(const decoded_block &block) const {
        for (u32 source = 0; source < static_cast<u32>(block.page_count - block.wait_page_count); ++source) {
            const u32 linear = source
                ? (block.start_linear & ~0xfffu) + block.source_linear_page_offset(source)
                : block.start_linear;
            if (!fetch_a_entry_proven(linear)) return false;
        }
        return block.page_count != 0;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    void retire_cached_block_profile(const decoded_block &block);
    void close_block_onehit_interval(u64 now);
    void enter_block_onehit_interval(decoded_block &block);
#endif
    [[nodiscard]] decoded_block *link_cached_block(bool publish_dispatch = true);
    [[nodiscard]] decoded_cell *cached_cell();
    [[nodiscard]] static bool decoded_cell_ends_block(
        const decoded_cell_build &cell, bool native_hypercall_interior = false);
    [[nodiscard]] static bool decoded_cell_starts_interrupt_shadow(
        const decoded_cell &cell);
    [[nodiscard]] static bool decoded_block_self_loop(const decoded_cell *cells, u32 count);
    [[nodiscard]] static bool decoded_cell_para_state_terminal(const decoded_cell &cell);
    [[nodiscard]] static bool decoded_cell_may_set_synchronous_exit(
        const decoded_cell &cell, bool native_hypercall_interior = false);
    [[nodiscard]] u32 native_hypercall_flags_at(
        u32 instruction_linear, const decoded_cell &cell, u32 *cycles = nullptr) const;
    void note_native_hypercall(u32 instruction_linear, decoded_cell &cell) const {
        u32 cycles = 0;
        cell.immediate0 |= native_hypercall_flags_at(instruction_linear, cell, &cycles);
        if (cycles && !(dynamic_timing && !dynamic_paced))
            cell.modeled_cycles = static_cast<u16>(cell.modeled_cycles + instruction_ticks(cycles));
    }
    [[nodiscard]] bool add_ci_memory_guard(decoded_cell_build &cell, bool write);
    [[nodiscard]] bool add_ci_ed_memory_guard(decoded_cell_build &cell, bool write);
    [[nodiscard]] bool add_ci_host_mmu_guard(decoded_cell_build &cell);
    [[nodiscard]] bool add_ci_flat_host_mmu_guard(decoded_cell_build &cell,
                                                   u32 read_segments,
                                                   u32 write_segments,
                                                   u64 extra_required = 0);
    [[nodiscard]] bool add_ci_ed_host_mmu_guard(decoded_cell_build &cell,
                                                 u32 read_segments,
                                                 u32 write_segments,
                                                 u64 extra_required = 0);
    [[nodiscard]] cached_insfunc resolve_cell_exec(decoded_cell_build &cell);
    [[nodiscard]] cached_insfunc resolve_limited_cs_interior_exec(decoded_cell_build &cell);
    [[nodiscard]] cached_insfunc checked_ci_cell_exec(const decoded_cell &cell, u8 owner_mode);
    [[nodiscard]] cached_insfunc reselect_ci_cell_exec(
        const decoded_cell &cell, u8 owner_mode, bool checked, u64 &required);
    void qualify_ci_hot_policy(decoded_block &block);
    void set_ci_checked_policy(decoded_block &block, bool checked);
    void collect_limited_cs_cells(decoded_block &block);
    void set_limited_cs_policy(decoded_block &block, bool interior);
    [[nodiscard]] bool limited_cs_interior_proven(const decoded_block &block) const;
    void promote_ci_checked_write(decoded_block &block, u32 index);
    void promote_ci_checked_memory(decoded_block &block, u32 index);
    void demote_ci_checked(decoded_block &block, u32 index);
    static void mark_ci_checked_memory(decoded_block &block) {
        block.no_host_mmu = true;
        block.ci_required_mask |= NSM_UNADOPTED;
    }
    template<bool Prefix, bool PreferNative>
    [[nodiscard]] cached_insfunc select_ci_block_entry(const decoded_block &block) const;
    void refresh_ci_dispatch_entries(decoded_block &block);
    void native_refresh_ci_callable(decoded_block &block);
    [[nodiscard]] cached_insfunc resolve_generic_cell_exec(const decoded_cell_build &cell,
                                                          bool single = false);
    template<bool Checked>
    [[nodiscard]] cached_insfunc resolve_generic_cell_exec_policy(
        const decoded_cell_build &cell, bool single);
    template<u8 Opcode>
    [[nodiscard]] cached_insfunc resolve_esc_leaf(decoded_cell_build &cell, u8 subop);
    [[nodiscard]] u64 cached_block_hash(const decoded_block &block) const;
    struct hash_memo_state { u32 physical{}, bytes{}; u64 hash{}; bool valid{}; };
    mutable hash_memo_state hash_memo{};
    u32 hash_memo_depth{};
    struct hash_memo_scope {
        core *cpu;
        explicit hash_memo_scope(core *c) : cpu(c) {
            if (!cpu->hash_memo_depth++) cpu->hash_memo.valid = false;
        }

        ~hash_memo_scope() {
            if (!--cpu->hash_memo_depth) cpu->hash_memo.valid = false;
        }
    };
    [[gnu::noinline, gnu::cold, nodiscard]]
    u64 cached_block_hash_slow(const decoded_block &block) const;
    enum cached_block_current_result : u8 {
        cached_block_stale = 0,
        cached_block_unchanged,
        cached_block_hash_converged,
    };
    [[gnu::noinline, gnu::cold, nodiscard]]
    cached_block_current_result cached_block_revalidate_changed(
        decoded_block &block, u32 mismatched_pages);
    [[nodiscard]] cached_block_current_result cached_block_current(
        decoded_block &block, u32 physical, u8 mode);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    [[nodiscard]] bool cached_dispatch_validate(decoded_block &block) requires(hot_slow);
#endif
    [[gnu::always_inline, nodiscard]]
    decoded_block *follow_cached_direct_link();
    [[nodiscard]] u32 cached_block_cycles_before(const decoded_cell *cell) const;
    void advance_decoded_eip(u8 length);
    [[nodiscard]] u8 immediate8();
    [[nodiscard]] u16 immediate16();
    [[nodiscard]] u32 immediate32();
    [[nodiscard]] u8 raw_modrm();
    void calculate_decoded_ea(const decoded_ea &ea);
    void note_code_write(u32 physical, u32 size);
    bool run_cached_chain(decoded_block &block, u64 *master_cycles,
                                               const i64 *next_event,
                                               u64 fallback_deadline);
    __attribute__((noinline)) void run_cached_ci(decoded_block &block, u32 first_index = 0,
                                               bool fresh_entry = false, bool sensitive = false);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    __attribute__((noinline)) void run_cached_tier(ci_dispatch_entry &entry);
#endif
    [[nodiscard]] bool begin_instruction(bool check_interrupts, instruction_context &context,
                                         bool account_flags = true);
    [[nodiscard]] u32 finish_instruction(const instruction_context &context, decoded_cell *cell);
    [[nodiscard]] bool cached_post_instruction_fault_possible() const {
        return d.gp_after || (traits::isa386 &&
            d.start_IP + d.fetched > segd[SEG_CS].limit);
    }
    [[gnu::noinline, nodiscard]] u32 finish_cached_instruction(bool clear_rf_after,
                                                               decoded_cell *cell,
                                                               bool already_profiled = false);
    [[gnu::always_inline]] void load_cached_cell(decoded_cell &cell);
    void execute_decoded_cell_once(decoded_cell &cell);
    [[gnu::always_inline]] void clear_cached_instruction_transients();
    void restore_restart_regs();
    void apply_native_top_adjust();

public:
    struct {
        i32 seg_override{-1}; // 0=ES 1=CS 2=SS 3=DS 4=FS 5=GS
        bool osize32{};
        bool asize32{};
        u8 rep{}; // 0xF2 = REPNE, 0xF3 = REP
        u32 start_IP{};
        u8 opcode{};
        u8 opcode2{};
        u8 modrm{};
        u32 ea_off{};
        u32 ea_seg{};
        bool ea_is_reg{};
        bool ea_uses_esp{}; // memory EA has ESP as its base: POP evaluates post-pop
        u32 fetched{};
        alignas(8) bool virtual_block_end{};
        bool trap_pending{};
        bool gp_after{};
        bool string_op{};
        bool delivering{};
        bool abort_now{};
        bool rep_budget_end{};
        u8 rm_phys_size{};
        bool has_lock{};
        bool undefined_sib{};
        u32 rm_lin{};
        u32 rm_phys{};
        bool fetch_phys_valid{};
        u32 fetch_linear_page{};
        u32 fetch_physical_page{};
        i8 access_cpl{-1};
        u32 cyc{};
    } d{};
    decltype(d) native_fault_ci_decode{};
    static_assert(sizeof(bool) == 1);
    static_assert(offsetof(decltype(d), virtual_block_end) % alignof(u64) == 0);
    static_assert(offsetof(decltype(d), rm_phys_size) ==
                  offsetof(decltype(d), virtual_block_end) + 7);
    [[nodiscard]] bool &virtual_end() {
        return d.virtual_block_end;
    }

    [[nodiscard]] const bool &virtual_end() const {
        return d.virtual_block_end;
    }

    [[nodiscard]] bool access_cpl_active() const {
        return d.access_cpl >= 0;
    }

    [[nodiscard]] u8 effective_access_cpl() const {
        return d.access_cpl >= 0 ? static_cast<u8>(d.access_cpl) : cpl();
    }

    void set_access_cpl(u8 value) {
        d.access_cpl = static_cast<i8>(value);
    }

    void clear_access_cpl() {
        d.access_cpl = -1;
    }

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    struct native_lockstep_snapshot {
        REGS regs{};
        SEGD segd[6]{};
        decltype(d) decode{};
        REGS start_regs{};
        floatx80 fpu_st[8]{};
        f64 fpu_st_d[8]{};
        f32 fpu_st_f[8]{};
        u8 fpu_native_wide_mask{};
        u8 fpu_tag[8]{};
        u64 fpu_mmx[8]{};
        u8 fpu_mmx_raw_mask{};
        xmm_register xmm[8]{};
        u32 mxcsr{};
        u16 fpu_cw{}, fpu_sw{}, fpu_opcode{};
        u8 fpu_top{}, fpu_mode{}, fpu_precision{};
        u32 fpu_ins_off{}, fpu_data_off{};
        u16 fpu_ins_sel{}, fpu_data_sel{};
        bool fpu_host{};
        u64 cycles{}, native_state_mask{}, tsc_offset{};
        u32 timestamp_rate_denominator{};
        u64 timestamp_epoch_cycles{}, timestamp_epoch_value{};
        u32 msr_sysenter_cs{}, msr_sysenter_esp{}, msr_sysenter_eip{};
        mtrr_state mtrr{};
        pat_state pat{};
        p6_apic_base_state apic_base{};
        p6_poweron_state p6_poweron{};
        p6_l2_state p6_l2{};
        u32 mapping_epoch{};
        i8 native_top_adjust{};
        bool halted{}, shutdown{}, interrupt_inhibit{}, rf_pending_clear{};
        u8 last_exception_type{};
    };
    struct native_lockstep_access {
        u32 address{}, value{}, retired_before{};
        u8 size{};
    };
    struct native_lockstep_boundary {
        u32 retired_before{}, eip{};
        u64 master_cycles{};
        REGS regs{};
        std::array<tlb_entry, 2048> tlb{};
    };
    struct native_lockstep_diag {
        native_lockstep_snapshot before{};
        std::deque<native_lockstep_access> reads, writes, page_reads;
        std::deque<std::pair<u32, u64>> rep_deadlines;
        void *raw_bus_ptr{};
        x86_read8_t read8{}; x86_read16_t read16{}; x86_read32_t read32{};
        x86_write8_t write8{}; x86_write16_t write16{}; x86_write32_t write32{};
        x86_in8_t in8{}; x86_in16_t in16{}; x86_in32_t in32{};
        x86_out8_t out8{}; x86_out16_t out16{}; x86_out32_t out32{};
        u32 fast_ram_limit{}, fast_ram_no_debug_limit{};
        bool software_mmu_enabled{}, stack_cache_enabled{}, cached_chain_host_mmu{};
        u64 master_before{};
        u32 primary_retired0{};
        bool replaying{};
        std::unique_ptr<tlb_entry[]> shadow_tlb;
        std::array<tlb_entry, 2048> tlb_pre{};
        std::bitset<2048> tlb_primary_touched, tlb_shadow_synced;
        u32 code_linear{};
        std::vector<u8> code;
        const void *host_code{};
        size_t host_code_len{};
        std::vector<native_lockstep_boundary> boundaries;
        u64 failures{}, blocks{};
        bool active{}, access_mismatch{};
        bool raw_access_seen{};
    };
    std::unique_ptr<native_lockstep_diag> native_lockstep{};
    // Copying sigjmp_buf and restoring it later is not portable.
    fault_jmp_context native_lockstep_fault_jmp{};
    void native_lockstep_save(native_lockstep_snapshot &s);
    void native_lockstep_load(const native_lockstep_snapshot &s);
    void native_lockstep_begin(u32 byte_span, bool single_artifact);
    void native_lockstep_finish(u64 retired, u32 block_eip);
    void native_lockstep_abandon_primary();
    void native_lockstep_tlb_touch(u32 index);
    [[nodiscard]] u8 native_lockstep_fetch(u32 physical);
    [[nodiscard]] u8 native_lockstep_page_read8(u32 physical);
    [[nodiscard]] u32 native_lockstep_page_read32(u32 physical, bool historical = true);
    void native_lockstep_page_write8(u32 physical, u8 value);
    [[noreturn]] void native_lockstep_abort_access_compare();
    static u8 native_ls_read8(void *, u32);
    static u16 native_ls_read16(void *, u32);
    static u32 native_ls_read32(void *, u32);
    static void native_ls_write8(void *, u32, u8);
    static void native_ls_write16(void *, u32, u16);
    static void native_ls_write32(void *, u32, u32);
    static u8 native_ls_in8(void *, u16);
    static u16 native_ls_in16(void *, u16);
    static u32 native_ls_in32(void *, u16);
    static void native_ls_out8(void *, u16, u8);
    static void native_ls_out16(void *, u16, u16);
    static void native_ls_out32(void *, u16, u32);

    struct para_check_state {
        native_lockstep_snapshot before{}, interp{};
        std::unordered_map<u32, u8> overlay;
        std::unordered_map<u32, u32> store_eip;
        std::unordered_map<u32, bool> page_bits;
        std::vector<u32> eips;
        struct read_entry { u32 address{}, value{}; u8 size{}; bool port{}; };
        std::vector<read_entry> reads;
        size_t next{};
        bool consuming{};
        std::unique_ptr<tlb_entry[]> tlb_before;
        void *bus{};
        x86_read8_t read8{}; x86_read16_t read16{}; x86_read32_t read32{};
        x86_write8_t write8{}; x86_write16_t write16{}; x86_write32_t write32{};
        x86_in8_t in8{}; x86_in16_t in16{}; x86_in32_t in32{};
        x86_out8_t out8{}; x86_out16_t out16{}; x86_out32_t out32{};
        void (*guest_exception)(void *, u8, i32, u32, u32){};
        u32 fast_ram_limit{}, fast_ram_no_debug_limit{};
        bool software_mmu{}, stack_cache{}, host_mmu{};
        bool interpreting{}, active{}, compare{}, code_store{}, undefined_flags{};
        const char *left{};
        u64 deadline_saved{}, deadline_trick{};
        u32 instructions{}, code_linear{}, block_eip{};
        const void *host_code{}; size_t host_code_len{};
        std::vector<u8> code;
        std::string problems;
        u64 checked{}, compared{}, reports{}, flag_notes{};
        u64 skip_x87{}, skip_rep{}, left_device{}, left_port{}, left_fault{}, skip_system{}, skip_code{}, short_run{};
        u64 ran_past{};
        u32 imul_notes{};
        bool imul{};
    };
    std::unique_ptr<para_check_state> para_check;
    fault_jmp_context para_check_fault_jmp{};
    [[nodiscard]] bool para_check_ram(u32 address, u32 size) const;
    void para_check_problem(const char *format, ...);
    [[noreturn]] void para_check_leave(const char *why);
    [[nodiscard]] u32 para_check_read(u32 address, u8 size);
    void para_check_write(u32 address, u8 size, u32 value);
    [[nodiscard]] u32 para_check_in(u16 port, u8 size);
    void para_check_out(u16 port, u8 size, u32 value);
    void para_check_bus(bool checking);
    void para_check_interpret(u32 instructions);
    void para_check_begin(u32 instructions, u32 byte_span, const void *host_code, size_t host_code_len,
                          bool undefined_flags, bool imul);
    void para_check_finish();
    void para_check_skip(bool x87, bool rep, u32 eip, bool imul);
    void para_check_summary();
    static u8 para_check_read8(void *p, u32 a) { return static_cast<u8>(static_cast<core *>(p)->para_check_read(a, 1)); }
    static u16 para_check_read16(void *p, u32 a) { return static_cast<u16>(static_cast<core *>(p)->para_check_read(a, 2)); }
    static u32 para_check_read32(void *p, u32 a) { return static_cast<core *>(p)->para_check_read(a, 4); }
    static void para_check_write8(void *p, u32 a, u8 v) { static_cast<core *>(p)->para_check_write(a, 1, v); }
    static void para_check_write16(void *p, u32 a, u16 v) { static_cast<core *>(p)->para_check_write(a, 2, v); }
    static void para_check_write32(void *p, u32 a, u32 v) { static_cast<core *>(p)->para_check_write(a, 4, v); }
    static u8 para_check_in8(void *p, u16 port) { return static_cast<u8>(static_cast<core *>(p)->para_check_in(port, 1)); }
    static u16 para_check_in16(void *p, u16 port) { return static_cast<u16>(static_cast<core *>(p)->para_check_in(port, 2)); }
    static u32 para_check_in32(void *p, u16 port) { return static_cast<core *>(p)->para_check_in(port, 4); }
    static void para_check_out8(void *p, u16 port, u8 v) { static_cast<core *>(p)->para_check_out(port, 1, v); }
    static void para_check_out16(void *p, u16 port, u16 v) { static_cast<core *>(p)->para_check_out(port, 2, v); }
    static void para_check_out32(void *p, u16 port, u32 v) { static_cast<core *>(p)->para_check_out(port, 4, v); }
#endif

    fault_jmp_context fault_jmp{};
    REGS start_regs{}; // 286 faults are restartable
    u16 *reg16[8]{};
    u8 *reg8[8]{};
    u16 *sreg[4]{};
    u32 *reg32[8]{};

private:
    insfunc opcode_table[256]{};
    static constexpr insfunc primary_opcode_handler(u32 op);
    void build_opcode_table();
    u32 step_unchecked_impl(bool check_interrupts, bool force_generic = false);

#include "memory/mmu.inc"

    template<typename T>
    struct rmw_access {
        T value{};
        u8 *ram{};
        u32 physical{};
        u32 seg{};
        u32 off{};
        bool raw{};
        bool spanning{};
    };
    template<typename T>
    [[nodiscard]] T load_direct(const u8 *p) const {
        if constexpr (sizeof(T) == 1) return *p;
        if constexpr (sizeof(T) == 2)
            return static_cast<T>(p[0] | (static_cast<u16>(p[1]) << 8));
        const u32 lo = p[0] | (static_cast<u32>(p[1]) << 8) |
                       (static_cast<u32>(p[2]) << 16) |
                       (static_cast<u32>(p[3]) << 24);
        if constexpr (sizeof(T) == 4) return static_cast<T>(lo);
        const u32 hi = p[4] | (static_cast<u32>(p[5]) << 8) |
                       (static_cast<u32>(p[6]) << 16) |
                       (static_cast<u32>(p[7]) << 24);
        return static_cast<T>(lo | (static_cast<u64>(hi) << 32));
    }

    template<typename T>
    void store_direct(u8 *p, T value) {
        p[0] = static_cast<u8>(value);
        if constexpr (sizeof(T) >= 2) p[1] = static_cast<u8>(value >> 8);
        if constexpr (sizeof(T) >= 4) {
            p[2] = static_cast<u8>(value >> 16);
            p[3] = static_cast<u8>(value >> 24);
        }
        if constexpr (sizeof(T) == 8) {
            p[4] = static_cast<u8>(value >> 32);
            p[5] = static_cast<u8>(value >> 40);
            p[6] = static_cast<u8>(value >> 48);
            p[7] = static_cast<u8>(value >> 56);
        }
    }

    template<typename T, bool LinearStack = false>
    [[gnu::noinline, nodiscard]] T cached_read_slow(u32 seg, u32 off, u32 linear,
                                                    bool single_page) {
        constexpr u32 size = sizeof(T);
        if (single_page) {
            const u32 physical = checked_data_xlate(linear, size, false);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (native_lockstep && bus_ptr == this) return read_physical<T>(physical);
#endif
            if (const u8 *ram = ram_at(physical, size))
                return load_direct<T>(ram);
            return read_physical<T>(physical);
        }
        if constexpr (size == 1) return rd8(seg, off);
        if constexpr (LinearStack) {
            if constexpr (size == 2) return rd16s(off);
            return rd32s(off);
        } else {
            if constexpr (size == 2) return rd16(seg, off);
            return rd32(seg, off);
        }
    }

    template<typename T, bool LinearStack = false>
    [[gnu::noinline]] void cached_write_slow(u32 seg, u32 off, u32 linear,
                                             bool single_page, T value) {
        constexpr u32 size = sizeof(T);
        if (single_page) {
            const u32 physical = checked_data_xlate(linear, size, true);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (native_lockstep && bus_ptr == this) {
                write_physical<T>(physical, value);
                return;
            }
#endif
            if (u8 *ram = ram_at(physical, size)) {
                bool unchanged = load_direct<T>(ram) == value;
#if !defined(__aarch64__)
                unchanged &= host_mmu_code_write_retry_page != (physical >> 12);
#endif
                if (unchanged) return;
                store_direct(ram, value);
                bump_code_page_span(physical, size);
                return;
            }
            write_physical<T>(physical, value);
            return;
        }
        if constexpr (size == 1) {
            wr8(seg, off, static_cast<u8>(value));
        } else if constexpr (LinearStack) {
            if constexpr (size == 2) wr16s(off, static_cast<u16>(value));
            else wr32s(off, static_cast<u32>(value));
        } else {
            if constexpr (size == 2) wr16(seg, off, static_cast<u16>(value));
            else wr32(seg, off, static_cast<u32>(value));
        }
    }

    template<typename T, bool GuardedFlatPaged = false, bool GuardedEdPaged = false,
             bool AssumeHostMmu = false, bool LinearStack = false, bool AssumeA32 = false,
             bool ForceChecked = false, bool DynamicFaultCycles = false>
    [[gnu::always_inline, nodiscard]] T cached_read(u32 seg, u32 off,
                                                    u32 fault_cycles = 0) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(phys(seg, off), sizeof(T), false, [&]() -> T {
#endif

        static_assert(!(GuardedFlatPaged && GuardedEdPaged));
        constexpr u32 size = sizeof(T);
        bool flat = true;
        if constexpr (GuardedEdPaged) {
            // Win9x commonly uses base-zero, 32-bit expand-down data segments.
            if (off <= segd[seg].limit) span_chk(seg, off, size);
        } else if constexpr (!GuardedFlatPaged) {
            flat = segd[seg].flat;
            if (!flat ||
                (traits::isa486 && (regs.CR0 & 0x00040000u) && regs.F.AC && cpl() == 3))
                span_chk(seg, off, size);
        }
        const u32 linear = GuardedFlatPaged || GuardedEdPaged || flat ? off : phys(seg, off);
#if defined(PC_CI_RUNTIME_PROFILES)
        if constexpr (size > 1) note_read_span(linear, size);
#endif
        if constexpr (AssumeA32) __builtin_assume(d.asize32);
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW) && X86_CI_RAW_SITES
        if constexpr (!ForceChecked && (GuardedFlatPaged || GuardedEdPaged || AssumeHostMmu))
            return ci_fault::load<T, DynamicFaultCycles>(
                this, executing_cell, host_mmu_raw_read_at(linear), fault_cycles);
#endif
        const bool single_page = size == 1 ||
                                 (LinearStack ? one_linear_page(linear, off, size)
                                              : one_page(linear, off, size));
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this)
            return cached_read_slow<T, LinearStack>(seg, off, linear, single_page);
#endif
        if (single_page) {
#if defined(PC_CI_RAW_WINDOW)
            if constexpr (!ForceChecked)
                if (const u8 *host = host_mmu_read_at(linear, size)) {
                    if constexpr (DynamicFaultCycles && ci_fault::raw_sites_available)
                        return ci_fault::load<T, DynamicFaultCycles>(
                            this, executing_cell, host, fault_cycles);
                    else return load_direct<T>(host);
                }
#endif
#if defined(PC_CI_RAW_ONLY)
            return cached_read_slow<T, LinearStack>(seg, off, linear, true);
#else
            if constexpr (GuardedFlatPaged || GuardedEdPaged) {
                if (const u8 *host = software_mmu_at<true, true>(linear, size, false))
                    return load_direct<T>(host);
                return cached_read_slow<T, LinearStack>(seg, off, linear, true);
            } else if (software_mmu_active()) {
                if (const u8 *host = software_mmu_at(linear, size, false))
                    return load_direct<T>(host);
                return cached_read_slow<T, LinearStack>(seg, off, linear, true);
            }
            if constexpr (!ForceChecked)
                if (const u8 *host = host_mmu_read_at(linear, size))
                    return load_direct<T>(host);
#endif
        }
        return cached_read_slow<T, LinearStack>(seg, off, linear, single_page);

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    template<typename T, bool GuardedFlatPaged = false, bool GuardedEdPaged = false,
             bool AssumeHostMmu = false, bool LinearStack = false, bool AssumeA32 = false,
             bool ForceChecked = false, bool DynamicFaultCycles = false>
    [[gnu::always_inline]] void cached_write(u32 seg, u32 off, T value,
                                             u32 fault_cycles = 0) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(phys(seg, off), sizeof(T), true, [&]() -> void {
#endif

        static_assert(!(GuardedFlatPaged && GuardedEdPaged));
        constexpr u32 size = sizeof(T);
        bool flat = true;
        if constexpr (GuardedEdPaged) {
            if (off <= segd[seg].limit) span_chk(seg, off, size);
        } else if constexpr (!GuardedFlatPaged) {
            flat = segd[seg].flat_write;
            if (!flat ||
                (traits::isa486 && (regs.CR0 & 0x00040000u) && regs.F.AC && cpl() == 3)) {
                span_chk(seg, off, size);
            }
            if (!flat && traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[seg].wr)
                fault_err(13, 0);
        }
        const u32 linear = GuardedFlatPaged || GuardedEdPaged || flat ? off : phys(seg, off);
        if constexpr (AssumeA32) __builtin_assume(d.asize32);
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW_WRITES) && X86_CI_RAW_SITES
        if constexpr (!ForceChecked && (GuardedFlatPaged || GuardedEdPaged || AssumeHostMmu)) {
            ci_fault::store<T, DynamicFaultCycles>(
                this, executing_cell, host_mmu_raw_write_at(linear), value, fault_cycles);
            return;
        }
#endif
        const bool single_page = size == 1 ||
                                 (LinearStack ? one_linear_page(linear, off, size)
                                              : one_page(linear, off, size));
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this) {
            cached_write_slow<T, LinearStack>(seg, off, linear, single_page, value);
            return;
        }
#endif
        if (single_page) {
#if defined(PC_CI_RAW_WINDOW_WRITES)
            if constexpr (!ForceChecked)
                if (u8 *host = host_mmu_write_at(linear, size)) {
                    if constexpr (ci_fault::raw_sites_available)
                        ci_fault::store<T, DynamicFaultCycles>(
                            this, executing_cell, host, value, fault_cycles);
                    else {
                        store_direct(host, value);
                        bump_code_page_span(host_mmu_mapped_physical(linear), size);
                    }
                    return;
                }
#endif
#if defined(PC_CI_RAW_ONLY)
            cached_write_slow<T, LinearStack>(seg, off, linear, true, value);
            return;
#else
            if constexpr (GuardedFlatPaged || GuardedEdPaged) {
                u32 physical{};
                if (u8 *host = software_mmu_at<true, true>(linear, size, true, &physical)) {
                    store_direct(host, value);
                    bump_code_page_span(physical, size);
                    return;
                }
                cached_write_slow<T, LinearStack>(seg, off, linear, true, value);
                return;
            } else if (software_mmu_active()) {
                u32 physical{};
                if (u8 *host = software_mmu_at(linear, size, true, &physical)) {
                    store_direct(host, value);
                    bump_code_page_span(physical, size);
                    return;
                }
                cached_write_slow<T, LinearStack>(seg, off, linear, true, value);
                return;
            }
            if constexpr (!ForceChecked)
                if (u8 *host = host_mmu_write_at(linear, size)) {
                    if constexpr (ci_fault::raw_sites_available)
                        ci_fault::store<T, DynamicFaultCycles>(
                            this, executing_cell, host, value, fault_cycles);
                    else {
                        store_direct(host, value);
                        bump_code_page_span(host_mmu_mapped_physical(linear), size);
                    }
                    return;
                }
#endif
        }
        cached_write_slow<T, LinearStack>(seg, off, linear, single_page, value);

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    template<typename T, bool AssumeHostMmu>
    [[gnu::always_inline, nodiscard]] T cached_string_read(u32 seg, u32 off) {
        return cached_read<T, AssumeHostMmu, false, AssumeHostMmu,
                           false, false, false, true>(seg, off, instruction_ticks(d.cyc));
    }

    template<typename T, bool AssumeHostMmu>
    [[gnu::always_inline]] void cached_string_write(u32 seg, u32 off, T value) {
        cached_write<T, AssumeHostMmu, false, AssumeHostMmu,
                     false, false, false, true>(seg, off, value, instruction_ticks(d.cyc));
    }

    template<typename T>
    [[nodiscard]] T read_physical(u32 physical) {
        if constexpr (sizeof(T) == 1) return call_out(read8, physical);
        if constexpr (sizeof(T) == 2) return phys_r16(physical);
        if constexpr (sizeof(T) == 4) return phys_r32(physical);
        return static_cast<T>(phys_r32(physical) |
                              (static_cast<u64>(phys_r32(physical + 4)) << 32));
    }

    template<typename T>
    void write_physical(u32 physical, T value) {
        if constexpr (sizeof(T) == 1) {
            note_code_write(physical, 1);
            call_out(write8, physical, static_cast<u8>(value));
        } else if constexpr (sizeof(T) == 2) {
            phys_w16(physical, static_cast<u16>(value));
        } else if constexpr (sizeof(T) == 4) {
            phys_w32(physical, static_cast<u32>(value));
        } else {
            phys_w32(physical, static_cast<u32>(value));
            phys_w32(physical + 4, static_cast<u32>(value >> 32));
        }
    }

    template<typename T>
    [[gnu::noinline, nodiscard]] rmw_access<T> resolve_rmw_slow(u32 seg, u32 off,
                                                               u32 linear,
                                                               bool single_page) {
        constexpr u32 size = sizeof(T);
        rmw_access<T> access{};
        access.seg = seg;
        access.off = off;
        if (single_page) {
            access.physical = xlate(linear, true);
            access.ram = ram_at(access.physical, size);
            access.value = access.ram ? load_direct<T>(access.ram)
                                      : read_physical<T>(access.physical);
            return access;
        }

        wr_probe(seg, off, size);
        access.spanning = true;
        if constexpr (size == 1) access.value = rd8(seg, off);
        else if constexpr (size == 2) access.value = rd16(seg, off);
        else if constexpr (size == 4) access.value = rd32(seg, off);
        else access.value = static_cast<T>(rd32(seg, off)) |
                            (static_cast<T>(rd32(seg, succ(off, 4))) << 32);
        return access;
    }

    template<typename T, bool GuardedFlatPaged = false, bool AssumeHostMmu = false,
             bool ForceChecked = false>
    [[gnu::always_inline, nodiscard]] rmw_access<T> resolve_rmw(u32 seg, u32 off) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(phys(seg, off), sizeof(T), false, [&]() -> rmw_access<T> {
#endif

        constexpr u32 size = sizeof(T);
        if constexpr (!GuardedFlatPaged) {
            span_chk(seg, off, size);
            if (traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[seg].wr)
                fault_err(13, 0);
        }

        rmw_access<T> access{};
        access.seg = seg;
        access.off = off;
        const u32 linear = GuardedFlatPaged ? off : phys(seg, off);
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW_WRITES) && X86_CI_RAW_SITES
        if constexpr (!ForceChecked && (GuardedFlatPaged || AssumeHostMmu)) {
            access.ram = host_mmu_raw_write_at(linear);
            access.value = ci_fault::load_rmw<T>(this, executing_cell, access.ram);
            access.raw = true;
            return access;
        }
#endif
        const bool single_page = one_page(linear, off, size);
        if (single_page) {
#if defined(PC_CI_RAW_WINDOW_WRITES)
            if constexpr (!ForceChecked)
                if (u8 *host = host_mmu_write_at(linear, size)) {
                    access.ram = host;
                    if constexpr (ci_fault::raw_sites_available) {
                        access.value = ci_fault::load_rmw<T>(this, executing_cell, host);
                        access.raw = true;
                    } else {
                        access.value = load_direct<T>(host);
                        access.physical = host_mmu_mapped_physical(linear);
                    }
                    return access;
                }
#endif
#if defined(PC_CI_RAW_ONLY)
            return resolve_rmw_slow<T>(seg, off, linear, true);
#else
            if constexpr (GuardedFlatPaged) {
                if (u8 *host = software_mmu_at<true, true>(linear, size, true,
                                                      &access.physical)) {
                    access.ram = host;
                    access.value = load_direct<T>(host);
                    return access;
                }
                return resolve_rmw_slow<T>(seg, off, linear, true);
            } else if (software_mmu_active()) {
                if (u8 *host =
                        software_mmu_at(linear, size, true, &access.physical)) {
                    access.ram = host;
                    access.value = load_direct<T>(host);
                    return access;
                }
                return resolve_rmw_slow<T>(seg, off, linear, true);
            }
            if constexpr (!ForceChecked)
                if (u8 *host = host_mmu_write_at(linear, size)) {
                    access.ram = host;
                    if constexpr (ci_fault::raw_sites_available) {
                        access.value = ci_fault::load_rmw<T>(this, executing_cell, host);
                        access.raw = true;
                    } else {
                        access.value = load_direct<T>(host);
                        access.physical = host_mmu_mapped_physical(linear);
                    }
                    return access;
                }
#endif
        }
        return resolve_rmw_slow<T>(seg, off, linear, single_page);

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    template<typename T>
    [[gnu::noinline, nodiscard]] rmw_access<T> resolve_write_slow(u32 seg, u32 off,
                                                                 u32 linear,
                                                                 bool single_page) {
        constexpr u32 size = sizeof(T);
        rmw_access<T> access{};
        access.seg = seg;
        access.off = off;
        if (single_page) {
            access.physical = xlate(linear, true);
            access.ram = ram_at(access.physical, size);
            return access;
        }
        wr_probe(seg, off, size);
        access.spanning = true;
        return access;
    }

    template<typename T, bool GuardedFlatPaged = false, bool AssumeHostMmu = false,
             bool ForceChecked = false>
    [[gnu::always_inline, nodiscard]] rmw_access<T> resolve_write(u32 seg, u32 off) {
        constexpr u32 size = sizeof(T);
        if constexpr (!GuardedFlatPaged) {
            span_chk(seg, off, size);
            if (traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[seg].wr)
                fault_err(13, 0);
        }
        rmw_access<T> access{};
        access.seg = seg;
        access.off = off;
        const u32 linear = GuardedFlatPaged ? off : phys(seg, off);
#if defined(PC_CI_RAW_ONLY) && defined(PC_CI_RAW_WINDOW_WRITES) && X86_CI_RAW_SITES
        if constexpr (!ForceChecked && (GuardedFlatPaged || AssumeHostMmu)) {
            access.ram = host_mmu_raw_write_at(linear);
            (void)ci_fault::load_for_write<T>(this, executing_cell, access.ram);
            access.raw = true;
            return access;
        }
#endif
        const bool single_page = one_page(linear, off, size);
        if (single_page) {
#if defined(PC_CI_RAW_WINDOW_WRITES)
            if constexpr (!ForceChecked)
                if (u8 *host = host_mmu_write_at(linear, size)) {
                    access.ram = host;
                    if constexpr (ci_fault::raw_sites_available) {
                        (void)ci_fault::load_for_write<T>(this, executing_cell, host);
                        access.raw = true;
                    } else access.physical = host_mmu_mapped_physical(linear);
                    return access;
                }
#endif
#if defined(PC_CI_RAW_ONLY)
            return resolve_write_slow<T>(seg, off, linear, true);
#else
            if constexpr (GuardedFlatPaged) {
                if (u8 *host = software_mmu_at<true, true>(linear, size, true,
                                                            &access.physical)) {
                    access.ram = host;
                    return access;
                }
                return resolve_write_slow<T>(seg, off, linear, true);
            } else if (software_mmu_active()) {
                if (u8 *host = software_mmu_at(linear, size, true, &access.physical)) {
                    access.ram = host;
                    return access;
                }
                return resolve_write_slow<T>(seg, off, linear, true);
            }
            if constexpr (!ForceChecked)
                if (u8 *host = host_mmu_write_at(linear, size)) {
                    access.ram = host;
                    if constexpr (ci_fault::raw_sites_available) {
                        (void)ci_fault::load_for_write<T>(this, executing_cell, host);
                        access.raw = true;
                    } else access.physical = host_mmu_mapped_physical(linear);
                    return access;
                }
#endif
        }
        return resolve_write_slow<T>(seg, off, linear, single_page);
    }

    template<typename T>
    [[gnu::always_inline]] void commit_rmw(rmw_access<T> &access, T value) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(phys(access.seg, access.off), sizeof(T), true, [&]() -> void {
#endif
#if defined(__aarch64__) || (defined(PC_CI_RAW_ONLY) && X86_CI_RAW_SITES)
        if (access.raw) {
            ci_fault::store<T>(this, executing_cell, access.ram, value);
            return;
        }
#endif

        if (access.ram) {
            store_direct(access.ram, value);
            bump_code_page_span(access.physical, sizeof(T));
        } else if (!access.spanning) {
            write_physical(access.physical, value);
        } else if constexpr (sizeof(T) == 2) {
            wr16(access.seg, access.off, static_cast<u16>(value));
        } else if constexpr (sizeof(T) == 4) {
            wr32(access.seg, access.off, static_cast<u32>(value));
        } else if constexpr (sizeof(T) == 8) {
            wr32(access.seg, access.off, static_cast<u32>(value));
            wr32(access.seg, succ(access.off, 4), static_cast<u32>(value >> 32));
        }

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    template<typename T>
    [[gnu::always_inline, nodiscard]] bool native_rmw_direct_commit_ok(
        const rmw_access<T> &access) {
        if (access.raw || !access.ram || access.spanning) return false;
        if (!code_page_version) return true;
        const u32 page = access.physical >> 12;
#if !defined(__aarch64__)
        if (host_mmu_code_write_retry_page == page) return false;
#endif
        if (code_page_version[page] == 0) return true;
#if defined(PC_CODE_WRITE_PROFILE)
        return false;
#else
        if (!code_page_spans) return false;
        const u32 off = access.physical & 0xFFFu;
        const u32 end = off + sizeof(T) - 1;
        u64 mask = 0;
        for (u32 chunk = off >> 6; chunk <= (end >> 6); chunk++)
            mask |= 1ull << chunk;
        if ((code_page_spans[page] & mask) && code_bytes_overlap(access.physical, sizeof(T)))
            return false;
#if defined(PC_CHURN_CENSUS) || defined(PC_CI_RUNTIME_PROFILES)
        bump_total++;
        bump_offspan++;
#endif
        return true;
#endif
    }

    template<typename T, rm_form Form, bool GuardedFlatPaged = false,
             bool AssumeHostMmu = false>
    [[gnu::always_inline, nodiscard]] T read_rm_form() {
        if constexpr (Form == rm_form::reg) {
            if constexpr (sizeof(T) == 1) return *reg8[d.modrm & 7];
            if constexpr (sizeof(T) == 2) return *reg16[d.modrm & 7];
            return *reg32[d.modrm & 7];
        } else if constexpr (Form == rm_form::memory) {
            return cached_read<T, GuardedFlatPaged, false, AssumeHostMmu>(d.ea_seg, d.ea_off);
        } else {
            if constexpr (sizeof(T) == 1) return read_rm8();
            if constexpr (sizeof(T) == 2) return read_rm16();
            return read_rm32();
        }
    }

    template<typename T, rm_form Form, bool AssumeHostMmu = false>
    [[gnu::always_inline]] void write_rm_form(T value) {
        if constexpr (Form == rm_form::reg) {
            if constexpr (sizeof(T) == 1) *reg8[d.modrm & 7] = static_cast<u8>(value);
            else if constexpr (sizeof(T) == 2) *reg16[d.modrm & 7] = static_cast<u16>(value);
            else *reg32[d.modrm & 7] = static_cast<u32>(value);
        } else if constexpr (Form == rm_form::memory) {
            cached_write<T, false, false, AssumeHostMmu>(d.ea_seg, d.ea_off, value);
        } else {
            if constexpr (sizeof(T) == 1) write_rm8(static_cast<u8>(value));
            else if constexpr (sizeof(T) == 2) write_rm16(static_cast<u16>(value));
            else write_rm32(static_cast<u32>(value));
        }
    }

    // A multi-byte store that spans two pages must fault before committing any byte: the whole
    // access is discarded, not partially applied.
    void wr_probe(u32 seg, u32 off, u32 size) {
        if (!traits::isa386 || !(regs.CR0 & 0x80000000u)) return;
        const u32 first = phys(seg, off);
        const u32 last = phys(seg, succ(off, size - 1));
        if ((first & ~0xFFFu) == (last & ~0xFFFu)) return;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] ci_profile->page_straddling_writes++;
#endif

        xlate(first, true);
        // CR2 must report the lowest faulting address, which for a spanning access is the page
        // boundary itself.
        xlate(last & ~0xFFFu, true);
    }

    void mem_probe(u32 seg, u32 off, u32 size, bool write) {
        span_chk(seg, off, size);
        if (write && traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[seg].wr)
            fault_err(13, 0);
        if (!traits::isa386 || !(regs.CR0 & 0x80000000u)) return;
        const u32 first = phys(seg, off);
        const u32 last = phys(seg, succ(off, size - 1));
        xlate(first, write);
        if ((first & ~0xFFFu) != (last & ~0xFFFu)) xlate(last & ~0xFFFu, write);
    }

    // Stack pointer updates wrap according to SS.B, independently of instruction address size;
    // a 16-bit stack range crossing the pointer wrap has two discontiguous segment ranges.
    void stack_mem_probe(u32 off, u32 size, bool write) {
        if (segd[SEG_SS].db) {
            span_chk(SEG_SS, off, size);
            if (write && traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[SEG_SS].wr)
                fault_err(13, 0);
            if (!traits::isa386 || !(regs.CR0 & 0x80000000u)) return;
            const u32 first = phys(SEG_SS, off);
            const u32 last = phys(SEG_SS, off + size - 1);
            xlate(first, write);
            if ((first & ~0xFFFu) != (last & ~0xFFFu)) xlate(last & ~0xFFFu, write);
            return;
        }
        off &= 0xFFFFu;
        const u32 first_size = std::min(size, 0x10000u - off);
        mem_probe(SEG_SS, off, first_size, write);
        if (first_size != size) mem_probe(SEG_SS, 0, size - first_size, write);
    }

    // Descriptor tables and TSS state are addressed linearly by the processor and use supervisor
    // page permissions even when the instruction or event originated at CPL 3.
    u8 sys_rd8(u32 lin) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(lin, 1, false, [&]() -> u8 {
#endif
        return call_out(read8, xlate(lin, false, true));
#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    u16 sys_rd16(u32 lin) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(lin, 2, false, [&]() -> u16 {
#endif

        lin &= traits::addr_mask;
        if ((lin & 0xFFFu) <= 0xFFEu) {
            const u32 physical = xlate(lin, false, true);
            if (const u8 *r = ram_at(physical, 2))
                return static_cast<u16>(r[0] | (r[1] << 8));
            return phys_r16(physical);
        }
        return sys_rd8(lin) |
               (static_cast<u16>(sys_rd8((lin + 1) & traits::addr_mask)) << 8);

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    u32 sys_rd32(u32 lin) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(lin, 4, false, [&]() -> u32 {
#endif

        lin &= traits::addr_mask;
        if ((lin & 0xFFFu) <= 0xFFCu) {
            const u32 physical = xlate(lin, false, true);
            if (const u8 *r = ram_at(physical, 4))
                return r[0] | (r[1] << 8) | (r[2] << 16) |
                       (static_cast<u32>(r[3]) << 24);
            return phys_r32(physical);
        }
        return sys_rd16(lin) |
               (static_cast<u32>(sys_rd16((lin + 2) & traits::addr_mask)) << 16);

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    void sys_wr8(u32 lin, u8 val) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(lin, 1, true, [&]() -> void {
#endif

        const u32 physical = xlate(lin, true, true);
        note_code_write(physical, 1);
        call_out(write8, physical, val);

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    void sys_wr16(u32 lin, u16 val) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(lin, 2, true, [&]() -> void {
#endif

        lin &= traits::addr_mask;
        if ((lin & 0xFFFu) <= 0xFFEu) {
            const u32 physical = xlate(lin, true, true);
            if (u8 *r = ram_at(physical, 2)) {
                note_code_write(physical, 2);
                store_direct(r, val);
            } else {
                phys_w16(physical, val);
            }
            return;
        }
        const u32 lin1 = (lin + 1) & traits::addr_mask;
        xlate(lin, true, true);
        xlate(lin1, true, true);
        sys_wr8(lin, static_cast<u8>(val));
        sys_wr8(lin1, static_cast<u8>(val >> 8));

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    void sys_wr32(u32 lin, u32 val) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(lin, 4, true, [&]() -> void {
#endif

        lin &= traits::addr_mask;
        if ((lin & 0xFFFu) <= 0xFFCu) {
            const u32 physical = xlate(lin, true, true);
            if (u8 *r = ram_at(physical, 4)) {
                note_code_write(physical, 4);
                store_direct(r, val);
            } else {
                phys_w32(physical, val);
            }
            return;
        }
        const u32 lin3 = (lin + 3) & traits::addr_mask;
        xlate(lin, true, true);
        xlate(lin3, true, true);
        sys_wr16(lin, static_cast<u16>(val));
        sys_wr16((lin + 2) & traits::addr_mask, static_cast<u16>(val >> 16));

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    u8 rd8(u32 seg, u32 off) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(phys(seg, off), 1, false, [&]() -> u8 {
#endif

        span_chk(seg, off, 1);
        const u32 linear = phys(seg, off);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this)
            return read_physical<u8>(xlate(linear, false));
#endif
#if !defined(PC_CI_RAW_ONLY)
        if (software_mmu_active()) {
            if (const u8 *r = software_mmu_at(linear, 1, false)) return *r;
        } else if (const u8 *r = host_mmu_read_at(linear, 1)) return *r;
#else
        const prepared_host_access prepared = prepare_host_access(linear, 1, false);
        if (prepared.host) return *prepared.host;
#endif
        const u32 p =
#if defined(PC_CI_RAW_ONLY)
            prepared.translated ? prepared.physical :
#endif
            xlate(linear, false);
        if (const u8 *r = ram_at(p, 1)) return *r;
        return call_out(read8, p);

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    void wr8(u32 seg, u32 off, u8 val) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(phys(seg, off), 1, true, [&]() -> void {
#endif

        span_chk(seg, off, 1);
        if (traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[seg].wr) fault_err(13, 0); // write to non-writable seg
        const u32 linear = phys(seg, off);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (native_lockstep && bus_ptr == this) {
            write_physical<u8>(xlate(linear, true), val);
            return;
        }
#endif
#if !defined(PC_CI_RAW_ONLY)
        u32 direct_physical{};
        if (software_mmu_active()) {
            if (u8 *r = software_mmu_at(linear, 1, true, &direct_physical)) {
                *r = val;
                bump_code_page_span(direct_physical, 1);
                return;
            }
        }
#else
        const prepared_host_access prepared = prepare_host_access(linear, 1, true);
        if (prepared.host) {
            *prepared.host = val;
            return;
        }
#endif
        const u32 p =
#if defined(PC_CI_RAW_ONLY)
            prepared.translated ? prepared.physical :
#endif
            xlate(linear, true);
        note_code_write(p, 1);
        if (u8 *r = ram_at(p, 1)) { *r = val; return; }
        call_out(write8, p, val);

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    [[nodiscard]] u32 succ(u32 off, u32 n) const {
        // Address size truncates the initial EA, not subsequent bytes of one
        // operand. On 386+ the segment limit determines whether its end is legal.
        if constexpr (traits::isa386) return off + n;
        return (off + n) & 0xFFFF;
    }

    // segment-register load: real mode = base tracks selector; protected mode reads the GDT
    // descriptor.
    void set_seg(u32 idx, u16 sel, bool validate = false) {
        set_seg_inner(idx, sel, validate);
        native_mask_refresh();
    }

    [[nodiscard]] SEGD descriptor_cache(u16 sel, const u8 *b) const {
        SEGD out{};
        out.base = b[2] | (b[3] << 8) | (b[4] << 16) | (static_cast<u32>(b[7]) << 24);
        u32 limit = b[0] | (b[1] << 8) | ((b[6] & 0x0F) << 16);
        out.limit = (b[6] & 0x80) ? ((limit << 12) | 0xFFF) : limit;
        out.db = (b[6] & 0x40) != 0;
        const bool data = !(b[5] & 0x08);
        out.wr = data && (b[5] & 0x02);
        out.ed = data && (b[5] & 0x04);
        out.pl = sel & 3;
        out.valid = true;
        out.flat = out.base == 0 && out.limit == 0xFFFF'FFFFu && !out.ed;
        out.flat_write = out.flat && out.wr;
        return out;
    }

    // Pentium's per-operand page-fault atomicity: separate pushes still commit sequentially and
    // stand if a later push faults.
    template<typename T>
    void staged_stack_write(const SEGD &ss_cache, u32 off, T value) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call((ss_cache.base + off) & traits::addr_mask, sizeof(T), true, [&]() -> void {
#endif
        constexpr u32 size = sizeof(T);
        if (!ss_cache.valid) fault(12);
        const u64 hi = static_cast<u64>(off) + size - 1;
        const u32 top = ss_cache.db ? 0xFFFF'FFFFu : 0xFFFFu;
        const bool bad = ss_cache.ed ? (off <= ss_cache.limit || hi > top)
                                     : hi > ss_cache.limit;
        if (bad) fault(12);
        if (!ss_cache.wr) fault_err(13, 0);

        u32 physical[size]{};
        for (u32 n = 0; n < size; n++)
            physical[n] = xlate((ss_cache.base + off + n) & traits::addr_mask, true);
        bool contiguous = true;
        for (u32 n = 1; n < size; n++) contiguous &= physical[n] == physical[0] + n;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (staged_stack_watch_options.physical_byte) [[unlikely]]
            note_staged_stack_write(physical, static_cast<u64>(value), size);
#endif
        if (contiguous) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (native_lockstep && bus_ptr == this) {
                write_physical<T>(physical[0], value);
                return;
            }
#endif
            note_code_write(physical[0], size);
            if (u8 *ram = ram_at(physical[0], size)) {
                store_direct<T>(ram, value);
            } else if constexpr (size == 4) {
                phys_w32(physical[0], static_cast<u32>(value));
            } else if constexpr (size == 2) {
                phys_w16(physical[0], static_cast<u16>(value));
            } else {
                call_out(write8, physical[0], static_cast<u8>(value));
            }
            return;
        }
        for (u32 n = 0; n < size; n++) {
            note_code_write(physical[n], 1);
            call_out(write8, physical[n], static_cast<u8>(value >> (n * 8)));
#if defined(PC_MEMORY_TIMING)
            end_memory_timing(begin_memory_timing((ss_cache.base + off + n) & traits::addr_mask, 1, true));
#endif
        }
#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    template<typename T>
    void staged_stack_push(const SEGD &ss_cache, u32 &esp, T value) {
        if (ss_cache.db) {
            const u32 next = esp - sizeof(T);
            staged_stack_write(ss_cache, next, value);
            esp = next;
        } else {
            const u16 next = static_cast<u16>(esp - sizeof(T));
            staged_stack_write(ss_cache, next, value);
            esp = (esp & 0xFFFF0000u) | next;
        }
    }

    template<typename T>
    [[nodiscard]] T staged_stack_read(const SEGD &ss_cache, u32 off) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call((ss_cache.base + off) & traits::addr_mask, sizeof(T), false, [&]() -> T {
#endif
        constexpr u32 size = sizeof(T);
        if (!ss_cache.valid) fault(12);
        const u64 hi = static_cast<u64>(off) + size - 1;
        const u32 top = ss_cache.db ? 0xFFFF'FFFFu : 0xFFFFu;
        const bool bad = ss_cache.ed ? (off <= ss_cache.limit || hi > top)
                                     : hi > ss_cache.limit;
        if (bad) fault(12);
        const u32 linear = (ss_cache.base + off) & traits::addr_mask;
        if ((linear & 0xFFFu) <= 0x1000u - size) {
            const u32 physical = xlate(linear, false);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (native_lockstep && bus_ptr == this) return read_physical<T>(physical);
#endif
            if (const u8 *ram = ram_at(physical, size)) return load_direct<T>(ram);
            if constexpr (size == 4) return static_cast<T>(phys_r32(physical));
            if constexpr (size == 2) return static_cast<T>(phys_r16(physical));
            return static_cast<T>(call_out(read8, physical));
        }
        T value{};
        for (u32 n = 0; n < size; n++) {
            value |= static_cast<T>(call_out(read8, xlate((linear + n) & traits::addr_mask, false)))
                     << (n * 8);
#if defined(PC_MEMORY_TIMING)
            end_memory_timing(begin_memory_timing((linear + n) & traits::addr_mask, 1, false));
#endif
        }
        return value;
#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    template<typename T>
    [[nodiscard]] T staged_stack_pop(const SEGD &ss_cache, u32 &esp) {
        const u32 off = ss_cache.db ? esp : static_cast<u16>(esp);
        const T value = staged_stack_read<T>(ss_cache, off);
        if (ss_cache.db) esp += sizeof(T);
        else esp = (esp & 0xFFFF0000u) | static_cast<u16>(esp + sizeof(T));
        return value;
    }

    void set_seg_inner(u32 idx, u16 sel, bool validate) {
        const auto publish_selector = [&] {
            switch (idx) {
                case SEG_ES: regs.ES = sel; break;
                case SEG_CS: regs.CS = sel; break;
                case SEG_SS: regs.SS = sel; break;
                case SEG_DS: regs.DS = sel; break;
                case SEG_FS: regs.FS = sel; break;
                case SEG_GS: regs.GS = sel; break;
                default: break;
            }
        };
        if (traits::isa386 && regs.F.VM) { // virtual-8086: segments behave like real mode
            segd[idx].base = static_cast<u32>(sel) << 4;
            segd[idx].limit = 0xFFFF;
            segd[idx].db = false;
            segd[idx].wr = true;
            segd[idx].ed = false;
            segd[idx].valid = true;
            segd[idx].pl = 3; // V86 runs at CPL 3
            segd[idx].flat = segd[idx].flat_write = false;
            publish_selector();
            if (idx == SEG_SS) {
                invalidate_stack_cache();
                if (cached_chain_active) cached_chain_host_mmu = false;
            }
            return;
        }
        if (traits::isa386 && (regs.CR0 & 1)) {
            if (!(sel & 0xFFFC)) { // null selector: loadable for DATA segs (unusable until reloaded);
                if (idx == SEG_CS || idx == SEG_SS) fault_err(13, 0); // CS/SS null load faults AT the load
                segd[idx].base = 0;
                segd[idx].limit = 0;
                segd[idx].db = false;
                segd[idx].wr = false;
                segd[idx].ed = false;
                segd[idx].flat = segd[idx].flat_write = false;
                segd[idx].valid = false;
                publish_selector();
                return;
            }
            // selector beyond its table limit -> #GP(sel); descriptor not present -> #NP(sel).
            // DOS extenders rely on these: real-mode segment values loaded in PM must fault
            // with the selector in the error code so their #GP handler can emulate.
            u32 tlim = (sel & 4) ? regs.LDTR.limit : regs.GDTR.limit;
            if (static_cast<u32>(sel & 0xFFF8) + 7 > tlim) fault_err(13, sel & 0xFFFC);
            u8 b[8];
            read_desc(sel, b);
            if (validate) { // type + privilege checks (before the present check, per Intel)
                u8 cpl = this->cpl(), rpl = sel & 3, dpl = (b[5] >> 5) & 3;
                bool sys = !(b[5] & 0x10), code = (b[5] & 0x08) != 0;
                bool conforming = code && (b[5] & 0x04), rw = (b[5] & 0x02) != 0;
                if (idx == SEG_SS) { // stack: writable data, RPL==CPL, DPL==CPL
                    if (sys || code || !rw || rpl != cpl || dpl != cpl) fault_err(13, sel & 0xFFFC);
                } else { // DS/ES/FS/GS: data or readable code; non-conforming needs DPL >= max(CPL,RPL)
                    if (sys || (code && !rw)) fault_err(13, sel & 0xFFFC);
                    if (!conforming && (dpl < cpl || dpl < rpl)) fault_err(13, sel & 0xFFFC);
                }
            }
            if (!(b[5] & 0x80)) fault_err(idx == SEG_SS ? 12 : 11, sel & 0xFFFC);
            mark_accessed(sel, b);
            segd[idx] = descriptor_cache(sel, b);
        } else { segd[idx].base = static_cast<u32>(sel) << 4; segd[idx].wr = true; segd[idx].ed = false; segd[idx].valid = true; segd[idx].pl = 0; } // real mode = CPL 0
        segd[idx].flat =
            segd[idx].base == 0 && segd[idx].limit == 0xFFFF'FFFFu && !segd[idx].ed;
        segd[idx].flat_write = segd[idx].flat && segd[idx].wr;
        publish_selector();
        if (idx == SEG_SS) {
            invalidate_stack_cache();
            if (cached_chain_active) cached_chain_host_mmu = false;
        }
    }

    // On a return to lesser privilege, IRET/RET far outward, any of DS/ES/FS/GS whose
    // descriptor DPL is more privileged than the new CPL becomes unusable and is nulled.
    // Conforming code is exempt.
    [[nodiscard]] u8 stale_seg_mask(u8 new_cpl) {
        const u32 segs[4] = {SEG_ES, SEG_DS, SEG_FS, SEG_GS};
        u16 *sel[4] = {&regs.ES, &regs.DS, &regs.FS, &regs.GS};
        u8 mask = 0;
        for (u32 k = 0; k < 4; k++) {
            if (!(*sel[k] & 0xFFFC)) continue; // already null
            u8 b[8];
            read_desc(*sel[k], b);
            u8 dpl = (b[5] >> 5) & 3;
            bool conforming = (b[5] & 0x1C) == 0x1C; // S=1, executable, conforming
            if (dpl < new_cpl && !conforming) mask |= static_cast<u8>(1u << k);
        }
        return mask;
    }

    void apply_stale_seg_mask(u8 mask) {
        const u32 segs[4] = {SEG_ES, SEG_DS, SEG_FS, SEG_GS};
        u16 *sel[4] = {&regs.ES, &regs.DS, &regs.FS, &regs.GS};
        for (u32 k = 0; k < 4; k++) {
            if (mask & (1u << k)) {
                *sel[k] = 0;
                segd[segs[k]] = {0, 0, false};
                segd[segs[k]].wr = false;
                segd[segs[k]].valid = false;
            }
        }
    }

    // 32-bit TSS: ESPn@4+8n, SSn@8+8n; 16-bit TSS: SPn@2+4n, SSn@4+4n. The TSS width comes
    // from the TR descriptor type.
    void read_tss_stack(u8 ring, u32 &sp, u16 &ss) {
        u32 t = regs.TR.base;
        u8 tb[8]; read_desc(regs.TR.sel, tb);
        bool tss32 = (tb[5] & 0x0F) == 0x09 || (tb[5] & 0x0F) == 0x0B;
        u32 spo = tss32 ? (4 + ring * 8u) : (2 + ring * 4u);
        u32 sso = tss32 ? (8 + ring * 8u) : (4 + ring * 4u);
        // the SS:SP pair must lie inside the TSS, else #TS(0)
        if (sso + 1 > regs.TR.limit) fault_err(10, 0);
        sp = tss32 ? sys_rd32(t + spo) : sys_rd16(t + spo);
        ss = sys_rd16(t + sso);
    }

    // The inner-ring stack from the current TSS: failures are #TS, except a well formed segment
    // that is simply absent, which is #SS.
    void load_tss_stack(u8 ring, u32 &sp, u16 &ss, SEGD &ss_cache, u8 &ss_access) {
        read_tss_stack(ring, sp, ss);
        if (!(ss & 0xFFFC)) fault_err(10, 0); // null stack selector for the target ring
        u8 b[8];
        read_desc_checked(ss, b, 10);
        if ((ss & 3) != ring || ((b[5] >> 5) & 3) != ring) fault_err(10, ss & 0xFFFC);
        if (!(b[5] & 0x10) || (b[5] & 0x08) || !(b[5] & 0x02)) fault_err(10, ss & 0xFFFC); // writable data
        if (!(b[5] & 0x80)) fault_err(12, ss & 0xFFFC);
        ss_cache = descriptor_cache(ss, b);
        ss_access = b[5];
    }

    // The table-limit check Intel requires before any use of a selector. The out-of-range
    // selector raises #GP for an ordinary transfer, #TS when it came out of a TSS.
    void read_desc_checked(u16 sel, u8 *b, u8 ec_vector) {
        u32 tlim = (sel & 4) ? regs.LDTR.limit : regs.GDTR.limit;
        if (static_cast<u32>(sel & 0xFFF8) + 7 > tlim) fault_err(ec_vector, sel & 0xFFFC);
        read_desc(sel, b);
    }

    // 8-byte supervisor-linear descriptor fetch honoring the selector's TI bit (GDT vs LDT)
    void read_desc(u16 sel, u8 *b) {
        u32 tbase = (sel & 4) ? regs.LDTR.base : regs.GDTR.base;
        u32 va = tbase + (sel & 0xFFF8u);
        const u32 lo = sys_rd32(va);
        const u32 hi = sys_rd32((va + 4) & traits::addr_mask);
        store_direct(b, lo);
        store_direct(b + 4, hi);
    }

    // Loading a selector into a segment register sets the descriptor's Accessed bit in memory;
    // an OS uses it to tell which descriptors have ever been used. Only application segments,
    // S=1, have this bit; for system descriptors that position means something else.
    void mark_accessed(u16 sel, const u8 *b) {
        mark_accessed(sel, b[5]);
    }

    void mark_accessed(u16 sel, u8 access) {
        if (!(access & 0x10) || (access & 0x01)) return;
        const u32 tbase = (sel & 4) ? regs.LDTR.base : regs.GDTR.base;
        sys_wr8((tbase + (sel & 0xFFF8u) + 5) & traits::addr_mask, access | 0x01);
    }

    u16 rd16s(u32 off) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(phys(SEG_SS, off), 2, false, [&]() -> u16 {
#endif

        const bool flat =
            stack_cache_enabled && segd[SEG_SS].flat;
        if (!flat ||
            (traits::isa486 && (regs.CR0 & 0x00040000u) && regs.F.AC && cpl() == 3))
            span_chk(SEG_SS, off, 2);
        const u32 lin = flat ? off : phys(SEG_SS, off);
#if defined(PC_CI_RUNTIME_PROFILES)
        note_read_span(lin, 2);
#endif
        if (one_linear_page(lin, off, 2)) {
#if defined(PC_CI_RAW_WINDOW)
            if (const u8 *r = stack_host_read_at(lin, 2))
                return static_cast<u16>(r[0] | (r[1] << 8));
#endif
#if !defined(PC_CI_RAW_ONLY)
            if (software_mmu_active()) {
                if (const u8 *r = software_mmu_at(lin, 2, false))
                    return static_cast<u16>(r[0] | (r[1] << 8));
            } else if (const u8 *r = stack_host_read_at(lin, 2)) {
                return static_cast<u16>(r[0] | (r[1] << 8));
            }
#endif
            const u32 p = xlate(lin, false);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (native_lockstep && bus_ptr == this) return read_physical<u16>(p);
#endif
            if (const u8 *r = ram_at(p, 2)) return static_cast<u16>(r[0] | (r[1] << 8));
            return phys_r16(p);
        }
        return call_out(read8, xlate(lin, false)) |
               (static_cast<u16>(call_out(read8, xlate(phys(SEG_SS, off + 1), false))) << 8);

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    void wr16s(u32 off, u16 val) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(phys(SEG_SS, off), 2, true, [&]() -> void {
#endif

        const bool flat =
            stack_cache_enabled && segd[SEG_SS].flat_write;
        if (!flat ||
            (traits::isa486 && (regs.CR0 & 0x00040000u) && regs.F.AC && cpl() == 3))
            span_chk(SEG_SS, off, 2);
        if (!flat && traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[SEG_SS].wr)
            fault_err(13, 0);
        const u32 lin = flat ? off : phys(SEG_SS, off);
        if (one_linear_page(lin, off, 2)) {
#if defined(PC_CI_RAW_ONLY)
            const auto prepared = prepare_host_access(lin, 2, true);
            if (prepared.host) {
                store_direct(prepared.host, val);
                return;
            }
#endif
#if !defined(PC_CI_RAW_ONLY)
            u32 direct_physical{};
            if (software_mmu_active()) {
                if (u8 *r = software_mmu_at(lin, 2, true, &direct_physical)) {
                    store_direct(r, val);
                    bump_code_page_span(direct_physical, 2);
                    return;
                }
            } else if (u8 *r = stack_host_write_at(lin, 2)) {
                store_direct(r, val);
                bump_code_page_span(host_mmu_mapped_physical(lin), 2);
                return;
            }
#endif
            const u32 p =
#if defined(PC_CI_RAW_ONLY)
                prepared.translated ? prepared.physical :
#endif
                xlate(lin, true);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (native_lockstep && bus_ptr == this) {
                write_physical<u16>(p, val);
                return;
            }
#endif
            note_code_write(p, 2);
            if (u8 *r = ram_at(p, 2)) {
                r[0] = static_cast<u8>(val);
                r[1] = static_cast<u8>(val >> 8);
            } else phys_w16(p, val);
            return;
        }
        // Probe both pages before committing either byte, preserving x86's all-or-nothing store.
        xlate(lin, true);
        const u32 lin1 = phys(SEG_SS, off + 1);
        if ((lin & ~0xFFFu) != (lin1 & ~0xFFFu)) xlate(lin1 & ~0xFFFu, true);
        write_physical<u8>(xlate(lin, true), static_cast<u8>(val));
        write_physical<u8>(xlate(lin1, true), static_cast<u8>(val >> 8));

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    u32 rd32s(u32 off) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(phys(SEG_SS, off), 4, false, [&]() -> u32 {
#endif

        const bool flat =
            stack_cache_enabled && segd[SEG_SS].flat;
        if (!flat ||
            (traits::isa486 && (regs.CR0 & 0x00040000u) && regs.F.AC && cpl() == 3))
            span_chk(SEG_SS, off, 4);
        const u32 lin = flat ? off : phys(SEG_SS, off);
#if defined(PC_CI_RUNTIME_PROFILES)
        note_read_span(lin, 4);
#endif
        if (one_linear_page(lin, off, 4)) {
#if defined(PC_CI_RAW_WINDOW)
            if (const u8 *r = stack_host_read_at(lin, 4))
                return r[0] | (r[1] << 8) | (r[2] << 16) |
                       (static_cast<u32>(r[3]) << 24);
#endif
#if !defined(PC_CI_RAW_ONLY)
            if (software_mmu_active()) {
                if (const u8 *r = software_mmu_at(lin, 4, false))
                    return r[0] | (r[1] << 8) | (r[2] << 16) |
                           (static_cast<u32>(r[3]) << 24);
            } else if (const u8 *r = stack_host_read_at(lin, 4)) {
                return r[0] | (r[1] << 8) | (r[2] << 16) |
                       (static_cast<u32>(r[3]) << 24);
            }
#endif
            const u32 p = xlate(lin, false);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (native_lockstep && bus_ptr == this) return read_physical<u32>(p);
#endif
            if (const u8 *r = ram_at(p, 4))
                return r[0] | (r[1] << 8) | (r[2] << 16) |
                       (static_cast<u32>(r[3]) << 24);
            return phys_r32(p);
        }
        return rd16s(off) | (static_cast<u32>(rd16s(off + 2)) << 16);

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }

    void wr32s(u32 off, u32 val) {
#if defined(PC_MEMORY_TIMING)
        return memory_timing_call(phys(SEG_SS, off), 4, true, [&]() -> void {
#endif

        const bool flat =
            stack_cache_enabled && segd[SEG_SS].flat_write;
        if (!flat ||
            (traits::isa486 && (regs.CR0 & 0x00040000u) && regs.F.AC && cpl() == 3))
            span_chk(SEG_SS, off, 4);
        if (!flat && traits::isa386 && (regs.CR0 & 1) && !regs.F.VM && !segd[SEG_SS].wr)
            fault_err(13, 0);
        const u32 lin = flat ? off : phys(SEG_SS, off);
        if (one_linear_page(lin, off, 4)) {
#if defined(PC_CI_RAW_ONLY)
            const auto prepared = prepare_host_access(lin, 4, true);
            if (prepared.host) {
                store_direct(prepared.host, val);
                return;
            }
#endif
#if !defined(PC_CI_RAW_ONLY)
            u32 direct_physical{};
            if (software_mmu_active()) {
                if (u8 *r = software_mmu_at(lin, 4, true, &direct_physical)) {
                    store_direct(r, val);
                    bump_code_page_span(direct_physical, 4);
                    return;
                }
            } else if (u8 *r = stack_host_write_at(lin, 4)) {
                store_direct(r, val);
                bump_code_page_span(host_mmu_mapped_physical(lin), 4);
                return;
            }
#endif
            const u32 p =
#if defined(PC_CI_RAW_ONLY)
                prepared.translated ? prepared.physical :
#endif
                xlate(lin, true);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (native_lockstep && bus_ptr == this) {
                write_physical<u32>(p, val);
                return;
            }
#endif
            note_code_write(p, 4);
            if (u8 *r = ram_at(p, 4)) {
                r[0] = static_cast<u8>(val);
                r[1] = static_cast<u8>(val >> 8);
                r[2] = static_cast<u8>(val >> 16);
                r[3] = static_cast<u8>(val >> 24);
            } else phys_w32(p, val);
            return;
        }
        // A spanning dword store probes the second page before the first half is visible.
        xlate(lin, true);
        const u32 lin3 = phys(SEG_SS, off + 3);
        if ((lin & ~0xFFFu) != (lin3 & ~0xFFFu)) xlate(lin3 & ~0xFFFu, true);
        wr16s(off, val & 0xFFFF);
        wr16s(off + 2, val >> 16);

#if defined(PC_MEMORY_TIMING)
        });
#endif
    }
    u16 rd16(u32 seg, u32 off);
    void wr16(u32 seg, u32 off, u16 val);
    u32 rd32(u32 seg, u32 off);
    void wr32(u32 seg, u32 off, u32 val);
    u8 fetch8();
    u16 fetch16();
    u32 fetch32();

    [[nodiscard]] u32 data_seg(u32 def);
    [[gnu::always_inline]] void fetch_modrm();
    template<rm_form Form>
    [[gnu::always_inline]] void prepare_modrm() {
        if constexpr (Form == rm_form::dynamic) {
            fetch_modrm();
        } else if (d.has_lock && traits::isa386) {
            lock_check();
        }
    }
    [[gnu::noinline]] void decode_modrm();
    void calc_ea();
    void calc_ea32();
    u16 read_rm16();
    u8 read_rm8();
    u32 read_rm32();
    void write_rm16(u16 val);
    void write_rm8(u8 val);
    void write_rm32(u32 val);

    void push16(u16 val);
    u16 pop16();
    void push32(u32 val);
    u32 pop32();
    template<bool GuardedFlatHost> void cached_push16(u16 val);
    template<bool GuardedFlatHost> u16 cached_pop16();
    template<bool GuardedFlatHost, bool GuardedEdHost = false>
    void cached_push32(u32 val);
    template<bool GuardedFlatHost> u32 cached_pop32();
    // fault_event: mark the saved EFLAGS with RF
    // INT n is IOPL-sensitive in V86 and checks the gate DPL; INT3/INTO check only the gate DPL;
    // INT1, ICEBP F1 on 386+, checks neither. Hardware events and exceptions check neither.
    enum : u8 { INT_EVENT = 0, INT_SOFTWARE = 1, INT_SOFTWARE_EXCEPTION = 2, INT_ICEBP = 3 };
    void do_interrupt(u8 vector, i32 err = -1, u8 sw = INT_EVENT, bool fault_event = false);
    // Intel's exception classes, used to decide what a fault raised during another fault's
    // delivery becomes.
    enum ex_type : u8 { ET_BENIGN = 0, ET_CONTRIBUTORY = 1, ET_PAGE_FAULT = 2, ET_DOUBLE_FAULT = 3 };
    static ex_type exception_type_of(u8 vector);
    i32 begin_fault_delivery(u8 vector);
    [[noreturn]] void fault(u8 vector); // fault-class exception: pushes the FAULTING IP on 286+
    [[noreturn]] void fault_err(u8 vector, u16 err);
    [[noreturn]] void fault_keep_flags(u8 vector); // divider #DE: registers roll back, computed flags stand
    [[gnu::always_inline]] void far_transfer(u16 sel, u32 off, bool is_call, u32 ret_off);
    [[gnu::always_inline]] void pm_ret_far(u16 imm); // PM far RET: outer-ring returns restore the caller SS:ESP
    // hardware task switch. src: 0=JMP; 1=CALL/INT, nested: sets NT + back-link; 2=IRET, return
    // to back-link.
    void task_switch(u16 tss_sel, i32 src, u32 ret_eip,
                     bool push_error = false, u32 error_code = 0);
    void tss_set_busy(u16 sel, bool busy); // flip the B bit in a TSS descriptor's access byte
    void div286(bool w, bool sign, u32 divisor);
    void div386_32(bool sign, u32 divisor);
    template<bool DirectCell>
    [[gnu::always_inline]] void div286_impl(bool w, bool sign, u32 divisor, decoded_cell *cell);
    template<bool DirectCell>
    [[gnu::always_inline]] void div386_32_impl(bool sign, u32 divisor, decoded_cell *cell);
    void checkpoint(); // REP iteration boundary: faults roll back here, not to instruction start
    void check_eip() { if (traits::isa386 && regs.EIP > segd[SEG_CS].limit) fault(13); } // target past CS limit -> #GP
    // effective current privilege level: forced to 3 while in virtual-8086 mode, EFLAGS.VM. After a
    // real-mode->PM switch, LMSW/MOV CR0, that sets PE without reloading CS, the real-mode CS
    // value's low bits are segment bits, not an RPL; the CPL stays 0 until CS reloads.
    //
    // The 486 pulled most common integer operations down to 1 clock register-to-register, 2 for a
    // memory source and 3 for a memory destination.
    [[nodiscard]] static constexpr u32 cyc(u32 v386, u32 v486, u32 p5, u32 p6) {
        return traits::timing_p6 ? p6 : traits::timing_p5 ? p5
                                : traits::isa486                              ? v486 : v386;
    }

    [[nodiscard]] static constexpr u32 cyc(u32 v386, u32 v486, u32 p5) {
        return cyc(v386, v486, p5, p5);
    }

    [[nodiscard]] static constexpr u32 cyc(u32 v386, u32 v486) {
        return cyc(v386, v486, v486, v486);
    }
    [[nodiscard]] u32 modeled_instruction_cycles(u32 legacy) const;
    [[nodiscard]] u32 modeled_x87_cycles() const;
    [[nodiscard]] u8 cpl() const { return regs.F.VM ? 3 : segd[SEG_CS].pl; }
    // CLI/STI and I/O are IOPL-sensitive: in protected mode (and V86, where CPL is forced to 3)
    // they require CPL <= IOPL, otherwise #GP(0). Real mode always permits them.
    [[nodiscard]] bool iopl_ok() const {
        if (!(traits::isa386 && (regs.CR0 & 1))) return true;
        return cpl() <= regs.F.IOPL;
    }

    // Unlike CLI/STI, I/O instructions are not purely IOPL-gated on a 386: an unprivileged
    // protected-mode access, and EVERY V86 access regardless of IOPL, consults the TSS I/O
    // permission bitmap, and only a set bit or a bitmap that does not cover the port faults.
    // Windows 95 runs V86 code with IOPL=3 so PUSHF/CLI run direct while VPICD still traps the
    // virtual PIC's ports through the bitmap.
    [[nodiscard]] bool io_permitted(u16 port, u32 bytes) {
        if (!(traits::isa386 && (regs.CR0 & 1))) return true; // real mode: unrestricted
        if (!regs.F.VM && cpl() <= regs.F.IOPL) return true; // privileged PM: direct
        u8 tb[8]; read_desc(regs.TR.sel, tb);
        const u8 type = tb[5] & 0x0F;
        if (type != 0x09 && type != 0x0B) return false; // no 32-bit TSS: no bitmap -> #GP
        const u32 iobase = sys_rd16(regs.TR.base + 0x66);
        for (u32 i = 0; i < bytes; i++) {
            const u32 p = port + i;
            const u32 off = iobase + (p >> 3);
            if (off > regs.TR.limit) return false; // bitmap does not cover the port
            if (sys_rd8(regs.TR.base + off) & (1u << (p & 7))) return false;
        }
        return true;
    }

    [[nodiscard]] u32 str_si() const { return d.asize32 ? regs.ESI : regs.SI; }
    [[nodiscard]] u32 str_di() const { return d.asize32 ? regs.EDI : regs.DI; }
    void adv_si(i32 delta) {
        if (d.asize32) regs.ESI += delta;
        else regs.SI += delta;
    }

    void adv_di(i32 delta) {
        if (d.asize32) regs.EDI += delta;
        else regs.DI += delta;
    }

    [[nodiscard]] bool cx_zero() const { return d.asize32 ? regs.ECX == 0 : regs.CX == 0; }
    void cx_dec() {
        if (d.asize32) regs.ECX--;
        else regs.CX--;
    }

    void cx_inc() {
        if (d.asize32) regs.ECX++;
        else regs.CX++;
    }

    [[nodiscard]] u32 rep_iteration_cycles(u32 legacy) const {
        if (!d.rep) return legacy;
        if constexpr (traits::timing_p5 || traits::timing_p6)
            return modeled_instruction_cycles(legacy);
        return legacy;
    }

    void begin_rep_budget(u32 iteration_cycles) {
        rep_count = rep_count_unbounded;
        if (!d.rep) return;

        if constexpr (traits::timing_p5 || traits::timing_p6)
            d.cyc = 0;

        if (rep_master_cycles && iteration_cycles) {
            const i64 event = rep_next_event ? *rep_next_event : -1;
            u64 deadline = event >= 0 ? static_cast<u64>(event) : rep_fallback_deadline;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (native_lockstep && native_lockstep->active) {
                auto &history = native_lockstep->rep_deadlines;
                if (!native_lockstep->replaying) {
                    history.emplace_back(native_lockstep_retired_hint, deadline);
                } else if (!history.empty() && history.front().first == native_lockstep_retired_hint) {
                    deadline = history.front().second;
                    history.pop_front();
                }
            }
#endif
            u64 current = *rep_master_cycles;
            if (native_executing)
                current += native_settle_prefix;
            else if (cached_chain_active && executing_cell)
                current += cached_block_cycles_before(executing_cell);
            current += instruction_ticks(d.cyc);

            iteration_cycles = instruction_ticks(iteration_cycles);
            const u64 remaining = deadline > current ? deadline - current : 0;
            u64 iterations = remaining / iteration_cycles;
            if (remaining % iteration_cycles) iterations++;
            if (!iterations) iterations = 1;
            if (iterations >= rep_count_unbounded) iterations = rep_count_unbounded - 1;
            rep_count = static_cast<u32>(iterations);
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]]
            ci_profile->note_rep_begin(d.opcode, segd[SEG_CS].base + d.start_IP,
                                       d.asize32 ? regs.ECX : regs.CX, rep_count,
                                       rep_count_unbounded);
#endif

    }

    void consume_rep_budget(u32 iterations = 1) {
        if (rep_count != rep_count_unbounded)
            rep_count = iterations < rep_count ? rep_count - iterations : 0;
    }

    [[nodiscard]] bool yield_exhausted_rep(bool repeat = true) {
        if (!d.rep) return false;
        asm volatile("" : "+m"(rep_count));
        if (rep_count != 0) return false;
        const bool incomplete = repeat && !cx_zero();
        regs.EIP = d.start_IP;
        if (!incomplete) advance_decoded_eip(d.fetched);
        d.rep_budget_end = true;
        return true;
    }

    void finish_rep_cycles(u32 iteration_cycles) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile && d.rep) [[unlikely]]
            ci_profile->note_rep_end(d.asize32 ? regs.ECX : regs.CX, d.rep_budget_end,
                                     d.abort_now);
#endif

        if constexpr (traits::timing_p5 || traits::timing_p6) {
            if (d.rep) {
                if (!d.cyc) d.cyc = iteration_cycles;
                return;
            }
        }
        d.cyc += 1;
    }

    // MOVS with overlapping source/destination ranges is sequential x86 copying, not
    // memcpy/memmove semantics.
    template<typename T>
    [[gnu::always_inline, nodiscard]] u32 batch_rep_movs(u32 src_seg) {
        constexpr u32 size = sizeof(T);
        if (!string_batch_enabled || !d.rep || regs.F.DF || !d.asize32 || !fast_ram ||
            !segd[src_seg].flat || !segd[SEG_ES].flat_write)
            return 0;

        u32 count = regs.ECX;
        if (!count) return 0;
        const u32 src_off = regs.ESI;
        const u32 dst_off = regs.EDI;
        u32 iterations = (0x1000u - (src_off & 0xFFFu)) / size;
        const u32 dst_iterations = (0x1000u - (dst_off & 0xFFFu)) / size;
        if (iterations > dst_iterations) iterations = dst_iterations;
        if (iterations > count) iterations = count;
        if (rep_count != rep_count_unbounded && iterations > rep_count)
            iterations = rep_count;
        if (iterations < 2) return 0;

        span_chk(src_seg, src_off, size);
        span_chk(SEG_ES, dst_off, size);
        const u32 bytes = iterations * size;
        const u32 src_physical = xlate(src_off, false);
        const u8 *src = ram_at(src_physical, bytes);
        if (!src) return 0;
        const u32 dst_physical = xlate(dst_off, true);
        u8 *dst = ram_at(dst_physical, bytes);
        if (!dst) return 0;

        for (u32 n = 0; n < iterations; n++) {
            const T value = load_direct<T>(src + n * size);
#if defined(PC_MEMORY_TIMING)
            end_memory_timing(begin_memory_timing(src_off + n * size, size, false));
#endif
            store_direct<T>(dst + n * size, value);
#if defined(PC_MEMORY_TIMING)
            end_memory_timing(begin_memory_timing(dst_off + n * size, size, true));
#endif
        }
        bump_code_page_span(dst_physical, bytes);
        regs.ESI += bytes;
        regs.EDI += bytes;
        regs.ECX -= iterations;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] {
            ci_profile->string_batch_calls++;
            ci_profile->string_batch_iterations += iterations;
            ci_profile->string_batch_bytes += bytes;
        }
#endif

        return iterations;
    }

    template<typename T>
    [[gnu::always_inline, nodiscard]] u32 batch_rep_stos(T value) {
        constexpr u32 size = sizeof(T);
        if (!string_batch_enabled || !d.rep || regs.F.DF || !d.asize32 || !fast_ram ||
            !segd[SEG_ES].flat_write)
            return 0;

        u32 count = regs.ECX;
        if (!count) return 0;
        const u32 dst_off = regs.EDI;
        u32 iterations = (0x1000u - (dst_off & 0xFFFu)) / size;
        if (iterations > count) iterations = count;
        if (rep_count != rep_count_unbounded && iterations > rep_count)
            iterations = rep_count;
        if (iterations < 2) return 0;

        span_chk(SEG_ES, dst_off, size);
        const u32 bytes = iterations * size;
        const u32 dst_physical = xlate(dst_off, true);
        u8 *dst = ram_at(dst_physical, bytes);
        if (!dst) return 0;

        for (u32 n = 0; n < iterations; n++) {
            store_direct<T>(dst + n * size, value);
#if defined(PC_MEMORY_TIMING)
            end_memory_timing(begin_memory_timing(dst_off + n * size, size, true));
#endif
        }
        bump_code_page_span(dst_physical, bytes);
        regs.EDI += bytes;
        regs.ECX -= iterations;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] {
            ci_profile->string_batch_calls++;
            ci_profile->string_batch_iterations += iterations;
            ci_profile->string_batch_bytes += bytes;
        }
#endif

        return iterations;
    }
    bool cord(bool w, u32 a, u32 b, u32 c, u32 &q, u32 &r);
    void div_grp3(bool w, bool sign, u32 divisor);

    template<typename T>
    struct alu_result {
        T value{};
        bool CF{};
        u8 PF{};
        bool AF{};
        bool ZF{};
        bool SF{};
        bool OF{};
    };
    template<typename T>
    [[gnu::always_inline, nodiscard]] alu_result<T> calculate_alu(u32 op, T a, T b);
    template<typename T>
    [[gnu::always_inline]] void commit_alu(const alu_result<T> &result, u32 op,
                                           u8 profile_mask = FP_ALL);
    template<typename T>
    [[gnu::always_inline]] void commit_alu_flags(const alu_result<T> &result, u32 op,
                                                u8 profile_mask, FLAGS_t &flags);
    void szp8(u8 val);
    void szp16(u16 val);
    u8 alu8(u32 op, u8 a, u8 b, u8 profile_mask = FP_ALL);
    u16 alu16(u32 op, u16 a, u16 b, u8 profile_mask = FP_ALL);
    u32 alu32(u32 op, u32 a, u32 b, u8 profile_mask = FP_ALL);
    void szp32(u32 val);
    u32 shift32(u32 op, u32 val, u32 count);
    u8 shift8(u32 op, u8 val, u32 count);
    u16 shift16(u32 op, u16 val, u32 count);
    [[gnu::always_inline]] u32 shift32_flags(u32 op, u32 val, u32 count, FLAGS_t &flags);
    [[gnu::always_inline]] u8 shift8_flags(u32 op, u8 val, u32 count, FLAGS_t &flags);
    [[gnu::always_inline]] u16 shift16_flags(u32 op, u16 val, u32 count, FLAGS_t &flags);

    template<u8 Opcode, bool Osize32, bool Register, u8 MemoryGuard = 0,
             bool FixedA32 = false>
    [[gnu::always_inline]] static void execute_cached_mov(core *cpu, const decoded_cell &cell);
    template<i32 FixedOpcode, rm_form Form = rm_form::dynamic, i32 FixedOsize = -1,
             bool GuardedMemory = false>
    [[gnu::always_inline]] static void ins_alu_rm_r_impl(core *cpu);
    template<i32 FixedOpcode, rm_form Form = rm_form::dynamic, i32 FixedOsize = -1,
             bool GuardedRead = false>
    [[gnu::always_inline]] static void ins_test_rm_r_impl(core *cpu);
    template<i32 FixedOpcode, rm_form Form = rm_form::dynamic, i32 FixedOsize = -1>
    [[gnu::always_inline]] static void ins_xchg_rm_r_impl(core *cpu);
    template<i32 FixedOpcode>
    static void ins_alu_seg_pushpop_impl(core *cpu);
    template<i32 FixedOpcode, bool DirectCell = false>
    static void ins_bcd_adjust_impl(core *cpu);
    template<i32 FixedOpcode>
    static void ins_inc_dec_r16_impl(core *cpu);
    template<i32 FixedOpcode, bool GuardedFlatHost = false, bool GuardedEdHost = false>
    static void ins_push_r16_impl(core *cpu);
    template<i32 FixedOpcode, bool GuardedFlatHost = false>
    static void ins_pop_r16_impl(core *cpu);
    template<i32 FixedOpcode>
    static void ins_jcc_impl(core *cpu);
    template<i32 FixedOpcode, i32 FixedSubop, rm_form Form = rm_form::dynamic,
             i32 FixedOsize = -1, bool AssumeHostMmu = false>
    [[gnu::always_inline]] static void ins_grp1_impl(core *cpu);
    template<i32 FixedOpcode, i32 FixedSubop, rm_form Form = rm_form::dynamic,
             i32 FixedOsize = -1, bool AssumeHostMmu = false>
    static void ins_grp2_impl(core *cpu);
    template<i32 FixedOpcode, i32 FixedSubop, rm_form Form = rm_form::dynamic,
             i32 FixedOsize = -1, bool AssumeHostMmu = false>
    static void ins_grp2_imm_impl(core *cpu);
    template<i32 FixedOpcode, i32 FixedSubop, rm_form Form = rm_form::dynamic,
             i32 FixedOsize = -1, bool AssumeHostMmu = false>
    static void ins_grp3_impl(core *cpu);
    template<i32 FixedOpcode>
    static void ins_flagop_impl(core *cpu);
    template<i32 FixedSubop, rm_form Form = rm_form::dynamic, bool AssumeHostMmu = false>
    static void ins_grp4_impl(core *cpu);
    template<i32 FixedSubop, rm_form Form = rm_form::dynamic, i32 FixedOsize = -1,
             bool AssumeHostMmu = false, bool GuardedEdStack = false>
    static void ins_grp5_impl(core *cpu);
    template<i32 FixedOpcode2, i32 FixedSubop, rm_form Form = rm_form::dynamic,
             i32 FixedOsize = -1, bool AssumeHostMmu = false>
    [[gnu::always_inline]] static void ins_0f_impl(core *cpu);
    template<i32 FixedOpcode2, i32 FixedSubop, rm_form Form = rm_form::dynamic,
             i32 FixedOsize = -1, bool AssumeHostMmu = false>
    [[gnu::always_inline]] static bool ins_0f386_impl(core *cpu);
    template<i32 FixedOpcode2, i32 FixedSubop, rm_form Form = rm_form::dynamic,
             i32 FixedOsize = -1, bool AssumeHostMmu = false>
    [[gnu::always_inline]] static bool ins_0f486_impl(core *cpu);
    template<i32 FixedOpcode2, i32 FixedSubop, rm_form Form = rm_form::dynamic,
             i32 FixedOsize = -1, bool AssumeHostMmu = false>
    [[gnu::always_inline]] static bool ins_0f586_impl(core *cpu);
    template<i32 FixedOpcode2, i32 FixedSubop, rm_form Form = rm_form::dynamic,
             i32 FixedOsize = -1, bool AssumeHostMmu = false>
    [[gnu::always_inline]] static bool ins_0f686_impl(core *cpu);
    void msr_instruction(bool write);
    void rdpmc_instruction();
    void sysenter_instruction(bool exit);
    bool descriptor_instruction(u8 op2, u32 sub, u16 sel, bool osize32, u32 reg);
    template<i32 FixedOpcode2, i32 FixedSubop, rm_form Form = rm_form::dynamic,
             i32 FixedOsize = -1, bool AssumeHostMmu = false>
    [[gnu::always_inline]] static bool ins_0fsse_impl(core *cpu);
    template<bool Direct, u8 Guard> struct simd_access {
        static_assert(Guard <= 2 && (Direct || Guard <= 1));
        core *cpu;
        decoded_cell *cell{};
        bool prepared{};
        [[gnu::always_inline]] void prepare();
        [[gnu::always_inline]] void fault(u32 vector);
        // MMX state waits: a pending x87 error is reported, #MF or FERR#, at this instruction.
        [[gnu::always_inline]] void x87_wait();
        [[gnu::always_inline]] void charge(u32 amount);
        template<rm_form Form> [[gnu::always_inline]] void prepare_modrm();
        [[gnu::always_inline]] u8 opcode2() const;
        [[gnu::always_inline]] u8 modrm() const;
        [[gnu::always_inline]] u8 rep() const;
        [[gnu::always_inline]] bool osize32() const;
        [[gnu::always_inline]] bool asize32() const;
        [[gnu::always_inline]] bool is_reg() const;
        [[gnu::always_inline]] i32 segment_override() const;
        [[gnu::always_inline]] u32 segment() const;
        [[gnu::always_inline]] u32 offset() const;
        [[gnu::always_inline]] u32 succ(u32 off, u32 n) const;
        [[gnu::always_inline]] u8 immediate8();
        template<typename T> [[gnu::always_inline]] void set_gpr(u32 reg, T value);
        template<typename T> [[gnu::always_inline]] T read(u32 seg, u32 off);
        template<typename T> [[gnu::always_inline]] void write(u32 seg, u32 off, T value);
        template<typename T, rm_form Form> [[gnu::always_inline]] T read_rm();
        template<typename T, rm_form Form> [[gnu::always_inline]] void write_rm(T value);
        [[gnu::always_inline]] u64 read64(u32 seg, u32 off);
        [[gnu::always_inline]] void write64(u32 seg, u32 off, u64 value);
        [[gnu::always_inline]] void probe(u32 seg, u32 off, u32 size, bool write,
                                          bool ordered = false);
    };
    struct simd_service_access {
        static constexpr bool direct = true;
        core *cpu;
        decoded_cell *cell;
        u8 replay[16]{};
        u32 replay_bytes{};
        u32 replay_offset{};
        bool prepared{true};
        [[nodiscard]] bool replayed(u32 off, u32 size) const {
            return replay_bytes && off - replay_offset < replay_bytes &&
                   off - replay_offset + size <= replay_bytes;
        }

        void prepare() {}
        void fault(u32 vector) { cpu->fault(vector); }
        void x87_wait() { if (host_fp_errors && cpu->fpu.pending()) cpu->fpu_error(); }
        void charge(u32) {}
        template<rm_form Form> void prepare_modrm() {}
        [[nodiscard]] u8 opcode2() const { return cell->opcode2; }
        [[nodiscard]] u8 modrm() const { return cell->modrm; }
        [[nodiscard]] u8 rep() const { return cell->rep; }
        [[nodiscard]] bool osize32() const { return cell->osize32; }
        [[nodiscard]] bool asize32() const { return cell->asize32; }
        [[nodiscard]] bool is_reg() const { return cell->ea.is_reg; }
        [[nodiscard]] i32 segment_override() const { return cell->seg_override; }
        [[nodiscard]] u32 segment() const {
            return cell->seg_override < 0 ? static_cast<u32>(cell->ea.default_seg)
                                          : static_cast<u32>(cell->seg_override);
        }

        [[nodiscard]] u32 gpr(u32 n) const {
            const u32 *const bank[8] = {&cpu->regs.EAX, &cpu->regs.ECX, &cpu->regs.EDX,
                                        &cpu->regs.EBX, &cpu->regs.ESP, &cpu->regs.EBP,
                                        &cpu->regs.ESI, &cpu->regs.EDI};
            return *bank[n & 7];
        }

        [[nodiscard]] u32 offset() const {
            const auto &ea = cell->ea;
            u32 off = static_cast<u32>(ea.displacement);
            if (ea.base != 0xFF) off += gpr(ea.base);
            if (ea.index != 0xFF) off += gpr(ea.index) << ea.scale;
            return cell->asize32 ? off : off & 0xFFFFu;
        }

        [[nodiscard]] u32 succ(u32 off, u32 n) const { return off + n; }
        [[nodiscard]] u8 immediate8() const { return static_cast<u8>(cell->immediate0); }
        template<typename T> void set_gpr(u32 reg, T value) {
            // Byte registers AL..BH are the low and second bytes of EAX..EBX.
            const u32 offset = sizeof(T) == 1 ? ((reg & 3) * 4 + (reg >> 2)) : reg * 4;
            __builtin_memcpy(reinterpret_cast<u8 *>(&cpu->regs) + offset, &value, sizeof(T));
        }

        template<typename T> [[nodiscard]] T get_gpr(u32 reg) const {
            const u32 offset = sizeof(T) == 1 ? ((reg & 3) * 4 + (reg >> 2)) : reg * 4;
            T value;
            __builtin_memcpy(&value, reinterpret_cast<const u8 *>(&cpu->regs) + offset,
                             sizeof(T));
            return value;
        }

        template<typename T> T read(u32 seg, u32 off) {
            if (replayed(off, sizeof(T))) {
                T value;
                __builtin_memcpy(&value, replay + (off - replay_offset), sizeof(T));
                return value;
            }
            if constexpr (sizeof(T) == 1) return cpu->rd8(seg, off);
            else if constexpr (sizeof(T) == 2) return cpu->rd16(seg, off);
            else if constexpr (sizeof(T) == 4) return cpu->rd32(seg, off);
            else return cpu->fpu_rd64(seg, off);
        }

        template<typename T> void write(u32 seg, u32 off, T value) {
            if constexpr (sizeof(T) == 1) cpu->wr8(seg, off, value);
            else if constexpr (sizeof(T) == 2) cpu->wr16(seg, off, value);
            else if constexpr (sizeof(T) == 4) cpu->wr32(seg, off, value);
            else cpu->fpu_wr64(seg, off, value);
        }

        template<typename T, rm_form Form> T read_rm() {
            if constexpr (Form == rm_form::memory) return read<T>(segment(), offset());
            else return get_gpr<T>(modrm() & 7);
        }

        template<typename T, rm_form Form> void write_rm(T value) {
            if constexpr (Form == rm_form::memory) write<T>(segment(), offset(), value);
            else set_gpr<T>(modrm() & 7, value);
        }

        u64 read64(u32 seg, u32 off) { return read<u64>(seg, off); }
        void write64(u32 seg, u32 off, u64 value) { cpu->fpu_wr64(seg, off, value); }
        void probe(u32 seg, u32 off, u32 size, bool write, bool = false) {
            cpu->mem_probe(seg, off, size, write);
        }
    };
    template<i32 Opcode2, rm_form Form, typename Access>
    [[gnu::always_inline]] static bool sse_body(core *cpu, Access &access);
    template<i32 Opcode2, rm_form Form, typename Access>
    [[gnu::always_inline]] static bool mmx_body(core *cpu, Access &access);
    template<u8 Opcode2, bool Memory, u8 Guard>
    X86_PRESERVE_NONE static void cached_simd(core *cpu, decoded_cell *cell);
    cached_insfunc resolve_simd_exec(decoded_cell_build &cell);
    cached_insfunc resolve_x87_exec(decoded_cell_build &cell);
    static void ins_alu_rm_r(core *cpu);
    static void ins_alu_seg_pushpop(core *cpu);
    static void ins_bcd_adjust(core *cpu);
    static void ins_inc_dec_r16(core *cpu);
    static void ins_push_r16(core *cpu);
    static void ins_pop_r16(core *cpu);
    static void ins_jcc(core *cpu);
    static void ins_grp1(core *cpu);
    static void ins_test_rm_r(core *cpu);
    static void ins_xchg_rm_r(core *cpu);
    static void ins_mov_rm_r(core *cpu);
    static void ins_mov_rm_seg(core *cpu);
    static void ins_lea(core *cpu);
    static void ins_pop_rm(core *cpu);
    template<bool GuardedFlatHost = false> static void ins_pop_rm_impl(core *cpu);
    static void ins_xchg_ax_r(core *cpu);
    static void ins_cbw(core *cpu);
    static void ins_cwd(core *cpu);
    static void ins_call_far(core *cpu);
    static void ins_wait(core *cpu);
    static void ins_pushf(core *cpu);
    template<bool GuardedFlatHost = false> static void ins_pushf_impl(core *cpu);
    static void ins_popf(core *cpu);
    template<bool GuardedFlatHost = false> static void ins_popf_impl(core *cpu);
    static void ins_sahf(core *cpu);
    static void ins_lahf(core *cpu);
    static void ins_mov_ax_moffs(core *cpu);
    template<bool AssumeHostMmu = false> static void ins_mov_ax_moffs_impl(core *cpu);
    static void ins_movs(core *cpu);
    template<bool AssumeHostMmu = false> static void ins_movs_impl(core *cpu);
    static void ins_cmps(core *cpu);
    template<bool AssumeHostMmu = false> static void ins_cmps_impl(core *cpu);
    static void ins_test_a_imm(core *cpu);
    static void ins_stos(core *cpu);
    template<bool AssumeHostMmu = false> static void ins_stos_impl(core *cpu);
    static void ins_lods(core *cpu);
    template<bool AssumeHostMmu = false> static void ins_lods_impl(core *cpu);
    static void ins_scas(core *cpu);
    template<bool AssumeHostMmu = false> static void ins_scas_impl(core *cpu);
    static void ins_mov_r_imm(core *cpu);
    static void ins_ret_near(core *cpu);
    template<bool GuardedFlatHost = false> static void ins_ret_near_impl(core *cpu);
    static void ins_les_lds(core *cpu);
    static void ins_mov_rm_imm(core *cpu);
    static void ins_ret_far(core *cpu);
    static void ins_int3(core *cpu);
    static void ins_int1(core *cpu);
    static void ins_int_imm(core *cpu);
    static void ins_into(core *cpu);
    static void ins_iret(core *cpu);
    static void ins_grp2(core *cpu);
    static void ins_aam(core *cpu);
    static void ins_aad(core *cpu);
    static void ins_salc(core *cpu);
    static void ins_xlat(core *cpu);
    template<bool AssumeHostMmu = false> static void ins_xlat_impl(core *cpu);
    static void ins_esc(core *cpu);
    static void esc_387(core *cpu);
    template<i32 FixedOpcode = -1, i32 FixedRegister = -1, i32 FixedSubop = -1,
             u8 MemoryGuard = 0>
    [[gnu::always_inline]] static void esc_387_impl(core *cpu);
    template<bool Direct, u8 Guard> struct x87_access {
        static constexpr bool direct = Direct;
        core *cpu;
        decoded_cell *cell{};
        bool prepared{};
        template<u32 Extra = 10> [[gnu::always_inline]] void prepare();
        template<u32 Extra = 10> [[gnu::always_inline]] void fault(u32 vector);
        [[gnu::always_inline]] void error();
        [[gnu::always_inline]] void charge();
        [[gnu::always_inline]] u32 eip() const;
        [[gnu::always_inline]] u32 offset() const;
        [[gnu::always_inline]] bool osize32() const;
        template<typename T> [[gnu::always_inline]] T read(u32 seg, u32 off);
        template<typename T> [[gnu::always_inline]] void write(u32 seg, u32 off, T value);
        [[gnu::always_inline]] u64 read64(u32 seg, u32 off);
        [[gnu::always_inline]] void write64(u32 seg, u32 off, u64 value);
        [[gnu::always_inline]] floatx80 read80(u32 seg, u32 off);
        [[gnu::always_inline]] void write80(u32 seg, u32 off, X87::core::value value);
    };
    template<i32 FixedOpcode, i32 FixedRegister, i32 FixedSubop, typename Access>
    [[gnu::always_inline]] static void esc_387_body(core *cpu, Access &access);
    template<i32 FixedOpcode, i32 FixedRegister, i32 FixedSubop, typename Access>
    [[gnu::always_inline]] static void esc_387_operation(core *cpu, Access &access);
    template<i32 FixedOpcode, typename Access>
    [[gnu::cold]] static void x87_note_error_source(core *cpu, Access &access);
    struct x87_replay_access {
        static constexpr bool direct = true;
        core *cpu;
        decoded_cell *cell;
        u32 guest_eip;
        u64 operand;
        u32 bytes;
        u32 operand_offset{};
        bool prepared{true};
        template<u32 Extra = 10> void prepare() {}
        template<u32 Extra = 10> void fault(u32 vector) {
            cpu->d.cyc += Extra;
            cpu->fault(vector);
        }

        void error() { cpu->fpu_error(); }
        void charge() {}
        [[nodiscard]] u32 eip() const { return guest_eip; }
        [[nodiscard]] u32 reg(u32 n) const {
            const u32 *const bank[8] = {&cpu->regs.EAX, &cpu->regs.ECX, &cpu->regs.EDX,
                                        &cpu->regs.EBX, &cpu->regs.ESP, &cpu->regs.EBP,
                                        &cpu->regs.ESI, &cpu->regs.EDI};
            return *bank[n & 7];
        }

        [[nodiscard]] u32 offset() const {
            const auto &ea = cell->ea;
            u32 off = static_cast<u32>(ea.displacement);
            if (ea.base != 0xFF) off += reg(ea.base);
            if (ea.index != 0xFF) off += reg(ea.index) << ea.scale;
            return cell->asize32 ? off : off & 0xFFFFu;
        }

        [[nodiscard]] bool osize32() const { return cell->osize32; }
        template<typename T> T read(u32 seg, u32 off) {
            if (bytes >= sizeof(T) && off == operand_offset) return static_cast<T>(operand);
            if constexpr (sizeof(T) == 1) return cpu->rd8(seg, off);
            else if constexpr (sizeof(T) == 2) return cpu->rd16(seg, off);
            else return cpu->rd32(seg, off);
        }

        template<typename T> void write(u32 seg, u32 off, T value) {
            if constexpr (sizeof(T) == 1) cpu->wr8(seg, off, value);
            else if constexpr (sizeof(T) == 2) cpu->wr16(seg, off, value);
            else cpu->wr32(seg, off, value);
        }

        u64 read64(u32 seg, u32 off) {
            if (bytes >= 8 && off == operand_offset) return operand;
            return cpu->fpu_rd64(seg, off);
        }

        void write64(u32 seg, u32 off, u64 value) { cpu->fpu_wr64(seg, off, value); }
        floatx80 read80(u32 seg, u32 off) {
            cpu->mem_probe(seg, off, 10, false);
            floatx80 value;
            value.low = read64(seg, off);
            value.high = read<u16>(seg, off + 8);
            return value;
        }

        void write80(u32 seg, u32 off, X87::core::value value) {
            cpu->mem_probe(seg, off, 10, true);
            const floatx80 bits = cpu->fpu.to_x80(value);
            write64(seg, off, bits.low);
            write<u16>(seg, off + 8, bits.high);
        }
    };
    template<u8 Opcode, bool Register, u8 Subop, u8 Guard>
    X86_PRESERVE_NONE static void cached_x87(core *cpu, decoded_cell *cell);
    void fpu_op_st0(u32 rf, X87::core::value b, bool wide_source = false); // ST(0) op b
    void fpu_op_sti(u32 rf, u32 i, bool do_pop); // ST(i) <- ST(i) op ST(0)
    [[nodiscard]] u64 fpu_rd64(u32 seg, u32 off);
    template<bool GuardedFlatHost> [[nodiscard]] u64 fpu_rd64_impl(u32 seg, u32 off);
    void fpu_wr64(u32 seg, u32 off, u64 val);
    template<bool GuardedFlatHost> void fpu_wr64_impl(u32 seg, u32 off, u64 val);
    [[nodiscard]] floatx80 fpu_rd80(u32 seg, u32 off);
    void fpu_wr80(u32 seg, u32 off, X87::core::value val);
    template<typename Access> [[gnu::always_inline]]
    void fpu_env_store(Access &access, u32 seg, u32 off, bool with_regs);
    template<typename Access> [[gnu::always_inline]]
    void fpu_env_load(Access &access, u32 seg, u32 off, bool with_regs);
    template<typename Access> [[gnu::always_inline]] void fpu_bcd_load(Access &access, u32 seg, u32 off);
    template<typename Access> [[gnu::always_inline]] void fpu_bcd_store(Access &access, u32 seg, u32 off);
    [[gnu::always_inline]] static u32 checked_near_branch_target(core *cpu, u32 target);
    static void ins_loop(core *cpu);
    static void ins_jcxz(core *cpu);
    static void ins_in_imm(core *cpu);
    static void ins_out_imm(core *cpu);
    static void ins_call_near(core *cpu);
    template<bool GuardedFlatHost = false, bool GuardedEdHost = false>
    static void ins_call_near_impl(core *cpu);
    static void ins_jmp_near(core *cpu);
    static void ins_jmp_far(core *cpu);
    static void ins_jmp_short(core *cpu);
    static void ins_in_dx(core *cpu);
    static void ins_out_dx(core *cpu);
    static void ins_hlt(core *cpu);
    static void ins_cmc(core *cpu);
    static void ins_grp3(core *cpu);
    static void ins_flagop(core *cpu);
    static void ins_grp4(core *cpu);
    static void ins_grp5(core *cpu);
    static void ins_pusha(core *cpu);
    template<bool GuardedFlatHost = false> static void ins_pusha_impl(core *cpu);
    static void ins_popa(core *cpu);
    template<bool GuardedFlatHost = false> static void ins_popa_impl(core *cpu);
    static void ins_bound(core *cpu);
    static void ins_arpl(core *cpu);
    static void ins_push_imm(core *cpu);
    template<bool GuardedFlatHost = false, bool GuardedEdHost = false>
    static void ins_push_imm_impl(core *cpu);
    static void ins_imul_imm(core *cpu);
    static void ins_ins(core *cpu);
    template<bool AssumeHostMmu = false> static void ins_ins_impl(core *cpu);
    static void ins_outs(core *cpu);
    template<bool AssumeHostMmu = false> static void ins_outs_impl(core *cpu);
    static void ins_grp2_imm(core *cpu);
    static void ins_enter(core *cpu);
    template<bool GuardedFlatHost = false> static void ins_enter_impl(core *cpu);
    static void ins_leave(core *cpu);
    template<bool GuardedFlatHost = false> static void ins_leave_impl(core *cpu);
    static void ins_0f(core *cpu);
    static void cpuid(core *cpu);
    template<bool DirectCell> [[gnu::always_inline]] static void cpuid_impl(core *cpu);
    // Report an unmasked FPU exception, by whichever route this part and its CR0.NE setting select.
    void fpu_error();
    void push_seg(u16 s);
    u16 pop_seg(u32 &esp);
    template<i32 FixedOp, rm_form Form = rm_form::dynamic, i32 FixedOsize = -1,
             bool AssumeHostMmu = false>
    void bit_op_impl(u32 op, bool imm, bool grp8);
    void bit_op(u32 op, bool imm, bool grp8);
    template<bool Left, rm_form Form = rm_form::dynamic, i32 FixedOsize = -1,
             i32 FixedOpcode2 = -1, bool AssumeHostMmu = false>
    void shld();
    void lock_check(); // 386: LOCK legal only on lockable op w/ memory destination
    bool takes_modrm[256]{};
    static void ins_ud(core *cpu);
    static_assert(std::is_same_v<decltype(&core::ins_in_dx), insfunc>);
    static_assert(std::is_same_v<decltype(&core::esc_387), insfunc>);
    static_assert(std::is_same_v<decltype(&core::cpuid), insfunc>);
public:
    u64 idle_ticks{};
};

} // namespace X86
