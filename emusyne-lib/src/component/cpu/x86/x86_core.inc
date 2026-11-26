#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <type_traits>
#if defined(__APPLE__) || defined(__linux__)
#include <execinfo.h>
#include <unistd.h>
#endif
#include "helpers/int.h"

#include "x86.h"
#include "emusyne_build_config.h"
#include "native/common/report.h"
#include "x86_internal.h"

namespace X86 {

#include "diagnostics/ci_profile.inc"
#include "diagnostics/state_trace.inc"
#include "diagnostics/memory_observer.inc"
#include "helpers/test_env.h"

template<variants V>
core<V>::core() : core(execution_config{}) {}

template<variants V>
core<V>::core(const execution_config &options) {
    if constexpr (V == v80686_p2) p6_l2.configure_pentium2_512k();
    ci_fault::initialize();
    if (!parity_table_built) {
        for (u32 i = 0; i < 256; i++) {
            u32 bits = 0;
            for (u32 b = 0; b < 8; b++) bits += (i >> b) & 1;
            parity_table[i] = (bits & 1) ? 0 : 1;
        }
        parity_table_built = true;
    }
    u16 *r16[8] = {&regs.AX, &regs.CX, &regs.DX, &regs.BX, &regs.SP, &regs.BP, &regs.SI, &regs.DI};
    u8 *r8[8] = {&regs.AL, &regs.CL, &regs.DL, &regs.BL, &regs.AH, &regs.CH, &regs.DH, &regs.BH};
    u16 *sr[4] = {&regs.ES, &regs.CS, &regs.SS, &regs.DS};
    u32 *r32[8] = {&regs.EAX, &regs.ECX, &regs.EDX, &regs.EBX, &regs.ESP, &regs.EBP, &regs.ESI, &regs.EDI};
    memcpy(reg32, r32, sizeof(reg32));
    memcpy(reg16, r16, sizeof(reg16));
    memcpy(reg8, r8, sizeof(reg8));
    memcpy(sreg, sr, sizeof(sreg));
    build_opcode_table();
    if constexpr (traits::isa386) tlb = std::make_unique<tlb_entry[]>(2048);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if constexpr (hot_slow) native_host_dispatch_init();
#endif
    configure_execution(options);
}

template<variants V>
void core<V>::configure_execution(const execution_config &options) {
    if (options.tiered_compilation && (!options.native || !options.asynchronous)) {
        std::fprintf(stderr, "[x86] tiered compilation requires asynchronous JIT\n");
        std::abort();
    }
    if (!persistent_current.empty() ||
        (options.instruction_limit && (!*options.instruction_limit || *options.instruction_limit > 4096)) ||
        (options.duration_divisor && *options.duration_divisor != 1100 && *options.duration_divisor != 2200)) {
        fprintf(stderr, "[x86] invalid execution configuration or CPU has already executed\n");
        std::abort();
    }
    if (!options.catalog.path.empty() &&
        (!options.native || !options.asynchronous || !options.catalog.limit)) {
        std::fprintf(stderr, "[x86] compilation catalogue requires async JIT and a nonzero record limit\n");
        std::abort();
    }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (!options.catalog.path.empty() && !options.native_diagnostics.compile_schedule.empty()) {
        std::fprintf(stderr, "[x86] compilation catalogue cannot share a diagnostic compiler schedule\n");
        std::abort();
    }
    if (!options.boundary_diagnostics.valid() || !options.state_trace.valid() ||
        !options.native_diagnostics.valid()) {
        fprintf(stderr, "[x86] invalid trace/boundary diagnostic selection\n");
        std::abort();
    }
    if (!options.native_diagnostics.compile_schedule.empty() &&
        (!options.native || !options.asynchronous)) {
        std::fprintf(stderr, "[x86] compiler schedule diagnostics require asynchronous JIT\n");
        std::abort();
    }
    boundary_physical_tick = 0;
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    if (options.native && (options.profiles.interpreter != runtime_profile_config::scope::off ||
                           options.profiles.flags)) {
        fprintf(stderr, "[x86] interpreter/flag profiling requires explicit CI execution\n");
        std::abort();
    }
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if (!options.profiles.aperture_path.empty() || !options.profiles.slow_path.empty()) {
        fprintf(stderr, "[x86] aperture profiling requires the HOT/SLOW backend\n");
        std::abort();
    }
#endif
#endif
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if (options.kernel_hot_view) {
        std::fprintf(stderr, "[x86] kernel HOT view requires the multi-bank HOT/SLOW backend\n");
        std::abort();
    }
#endif
    if (native_state) native_destroy();
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if constexpr (hot_slow) native_host_dispatch_kernel_hot = options.kernel_hot_view;
#endif
    native_cs_limit_pin_enabled = native_cs_limit_pin_hot = options.cs_limit_pin;
    execution_options = options;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    configure_state_trace(options.state_trace);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    configure_runtime_profiles(options.profiles);
#endif
    cached_chain_enabled = options.cached_chain;
    physical_block_cache_enabled = options.physical_blocks;
    cached_decode_cfg_enabled = options.shared_cfg;
    cached_decode_instruction_explicit = options.instruction_limit.has_value();
    cached_decode_instruction_limit = options.instruction_limit.value_or(64);
    cached_decode_duration_explicit = options.duration_divisor.has_value();
    cached_decode_cycle_divisor = options.duration_divisor.value_or(2200);
    if (cached_decode_clock_hz && !configure_cached_block_clock(cached_decode_clock_hz)) {
        fprintf(stderr, "[x86] execution configuration is incompatible with the CPU clock\n");
        std::abort();
    }
    native_first_entry = options.hot_threshold == 0;
    native_threshold = std::max(1u, options.hot_threshold);
    native_async_want = options.asynchronous;
    set_native_enabled(options.native);
    if constexpr (traits::timing_p5 || traits::timing_p6)
        if (!native_state) native_report_disable();
}

template<variants V>
core<V>::~core() {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    close_state_trace();
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    if constexpr (host_dispatch)
        if (!native_state && host_dispatch_reset) host_dispatch_reset(bus_ptr);
#endif
    native_destroy();
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    if constexpr (hot_slow) native_host_dispatch_destroy();
#endif
}


#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#include "diagnostics/native_lockstep.inc"

#include "diagnostics/para_check.inc"
#endif


template<variants V>
void core<V>::reset() {
    if (native_executing || cached_chain_active) {
        fprintf(stderr, "[x86] fatal: immediate reset while generated/cached code is active\n");
        abort();
    }
    restore_ci_source_store_successor();
    guest_reset_pending = false;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (ci_profile) ci_profile->reset();
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) flag_profile->reset();
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    if (tlb_profile) {
        *tlb_profile = {};
        tlb_profile->reset_flushes++;
    }
#endif

    flush_tlb();
    regs = REGS{};
    for (auto &v : xmm) v = {};
    mxcsr = 0x1F80;
    mxcsr_drop_host_status();
    tsc_offset = 0;
    timestamp_epoch_cycles = timestamp_epoch_value = 0;
    msr_sysenter_cs = msr_sysenter_esp = msr_sysenter_eip = 0;
    apic_base = {};
    p6_poweron.reset();
    p6_l2.reset();
    if (!apic_present) apic_base.value &= ~0x800u;
    mtrr = {}; pat = {};
    u32 driver_word = 0;
    memcpy(&driver_word, hypercall_acceleration.bytes.data() +
                            offsetof(native_hypercall_header, driver_word), sizeof driver_word);
    hypercall_acceleration = {};
    memcpy(hypercall_acceleration.bytes.data() + offsetof(native_hypercall_header, driver_word),
           &driver_word, sizeof driver_word);
    fpu.reset();
    if constexpr (traits::isa386) {
        // RESET starts at the top-of-4GB alias. CS's visible selector and hidden base do not
        // match until the BIOS performs its first far transfer.
        regs.CS = 0xF000;
        regs.EIP = 0xFFF0;
    } else {
        regs.CS = 0xFFFF;
        regs.IP = 0;
    }
    u16 sels[6] = {regs.ES, regs.CS, regs.SS, regs.DS, regs.FS, regs.GS};
    for (u32 i = 0; i < 6; i++) segd[i] = {static_cast<u32>(sels[i]) << 4, 0xFFFF, false};
    if constexpr (traits::isa386) segd[SEG_CS].base = 0xFFFF0000u;
    fset16(0);
    regs.CR0 = traits::isa386 ? 0x10u : 0xFFF0u; // 386 ET=1 (80387); 286 reset MSW
    regs.IDTR.base = 0;
    regs.IDTR.limit = traits::isa386 ? 0x03FF : 0x3FFF;
    halted = false;
    halt_wakes_at_event = false;
    wait_parked = 0;
    wait_cycle_from = 0;
    interrupt_inhibit = false;
    virtual_block_active = false;
    virtual_end() = false;
    active_cached_block = nullptr;
    pending_decode_block = nullptr;
    executing_cell = nullptr;
    cached_cell_index = 0;
    cached_cell_offset = 0;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    cached_chain_settled_cells = 0;
#endif
    cached_chain_settled_cycles = 0;
    native_burst_ci_cell = UINT32_MAX;
    native_dispatch_validation_owner = nullptr;
    native_fault_ci_owner = nullptr;
    native_fault_ci_cell = UINT32_MAX;
    native_code_write_ci_resume_pending = false;
    native_memory_reflect_ci_resume_pending = false;
    native_code_write_ci_resume_exit_after_retry = false;
    cached_chain_active = false;
    cached_chain_master_cycles = nullptr;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    cached_chain_retired = 0;
#endif
    cached_chain_host_mmu = false;
    cached_chain_force_checked = false;
    rep_master_cycles = nullptr;
    standalone_bus_wait = 0;
    rep_next_event = nullptr;
    rep_fallback_deadline = 0;
    rep_count = rep_count_unbounded;
    stack_cache_linear_page = 0xFFFF'FFFFu;
    stack_cache_read_page = nullptr;
    stack_cache_write_page = nullptr;
    restart_eip_only = false;
    mapping_epoch = 1;
    invalidate_fetch_a_cache();
    if (native_state) native_reset();
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    else if constexpr (host_dispatch) {
        if (host_dispatch_reset) host_dispatch_reset(bus_ptr);
    }
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
    discard_pending_persistent_block();
    persistent_front_cache.reset();
    persistent_current.clear();
    persistent_index.clear();
    persistent_slabs.clear();
    persistent_block_count = 0;
    para_region_superseded = nullptr;
    para_region_refused.clear();
#endif
    native_fpu_demoted.clear();
    code_page_version.reset();
    code_page_state.reset();
#if !defined(__aarch64__)
    host_mmu_code_write_retry_page = 0xFFFF'FFFFu;
    host_mmu_code_write_dispatch_committed = false;
#endif
    native_code_write_land_pending = false;
    native_checked_write_pending = nullptr;
    native_checked_write_site_owner = nullptr;
    native_checked_write_pending_cell = UINT32_MAX;
    native_store_promotion_count = 0;
    native_checked_write_source_start[0] = UINT32_MAX;
    native_checked_memory_site_owner = nullptr;
    native_checked_memory_site_cell = UINT32_MAX;
    native_checked_write_source_start[1] = UINT32_MAX;
    native_checked_write_source_end[0] = 0;
    native_checked_write_source_end[1] = 0;
    native_checked_write_self_invalidated = false;
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
    native_fault_pins_published = false;
#endif
    native_code_write_ci_resume_pending = false;
    native_memory_reflect_ci_resume_pending = false;
    native_code_write_ci_resume_exit_after_retry = false;
    native_force_checked_ci_once = false;
#if defined(PC_CI_RUNTIME_PROFILES)
    block_profile_lifetimes = 0;
    block_profile_entries = 0;
    block_profile_instructions = 0;
    memset(block_profile_hot_blocks, 0, sizeof block_profile_hot_blocks);
    memset(block_profile_future_entries, 0, sizeof block_profile_future_entries);
    memset(block_profile_future_instructions, 0, sizeof block_profile_future_instructions);
    block_profile_empty_slots = 0;
    block_profile_physical_aliases = 0;
    block_profile_mapping_aliases = 0;
    block_profile_mode_aliases = 0;
    block_profile_code_changes = 0;
    block_hotness_profile_dumped = false;
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    if (logical_block_profile) logical_block_profile->clear();
#endif

    rf_pending_clear = false;
    last_exception_type = ET_BENIGN;
    pin_INTR = pin_NMI = false;
    native_mask_refresh();
    if (native_state) {
        code_page_version = std::make_unique<u32[]>(1 << 20);
        code_page_state = std::make_unique<u8[]>(1 << 20);
        native_restart_catalog();
    }
    ci_clock_source = nullptr;
    ci_clock_bias = 0;
    ci_call_out_prefix = 0;
    cycles = 0;
}

#include "ci/owner_lifecycle.inc"

#include "decode/decoder.inc"

#include "decode/wait_calls.inc"

#include "ci/compiler.inc"

#include "memory/access.inc"

template<variants V>
void core<V>::do_interrupt(u8 vector, i32 err, u8 sw, bool fault_event) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (!(regs.CR0 & 1) || regs.F.VM) {
        const bool service = vector == 0x10 || vector == 0x15 || vector == 0x16 ||
                             vector == 0x1A || vector == 0x21 || vector == 0x2F;
        interrupt_census[(u64{vector} << 56) | (u64{sw} << 48) |
                         (u64{service ? regs.AH : 0u} << 40) |
                         (segd[SEG_CS].base + regs.EIP)]++;
    }
#endif
    d.delivering = true;
    invalidate_stack_cache();
    if (cached_chain_active) cached_chain_host_mmu = false;
    if (traits::isa386 && (regs.CR0 & 1)) { // protected mode: deliver through an IDT gate
        // In V86 only INT n is IOPL-sensitive; INT3/INTO/INT1 are taken with any IOPL. The check
        // precedes every IDT access.
        if (sw == INT_SOFTWARE && regs.F.VM && regs.F.IOPL < 3) fault(13);
        // the vector must be within the IDT limit, else #GP(vector*8 + IDT bit)
        if (static_cast<u32>(vector) * 8 + 7 > regs.IDTR.limit) fault_err(13, vector * 8 + 2);
        u32 va = regs.IDTR.base + static_cast<u32>(vector) * 8;
        u8 g[8];
        const u32 gate_lo = sys_rd32(va);
        const u32 gate_hi = sys_rd32((va + 4) & traits::addr_mask);
        store_direct(g, gate_lo);
        store_direct(g + 4, gate_hi);
        u16 gsel = g[2] | (g[3] << 8);
        u8 type = g[5] & 0x1F;
        u8 gate_dpl = (g[5] >> 5) & 3;
        // must be a task gate, or a 286/386 interrupt or trap gate. An application descriptor left
        // in the IDT has S=1 and so falls outside this set too; either way it is #GP(vector*8 + 2).
        if (type != 0x05 && type != 0x06 && type != 0x07 && type != 0x0E && type != 0x0F)
            fault_err(13, vector * 8 + 2);
        // INT n/INT3/INTO require the gate to be reachable from the current privilege (gate
        // DPL >= CPL); INT1 and hardware events skip this. Failing it is #GP(vector*8 + 2).
        if ((sw == INT_SOFTWARE || sw == INT_SOFTWARE_EXCEPTION) && cpl() > gate_dpl)
            fault_err(13, vector * 8 + 2);
        // the gate itself must be present, else #NP(vector*8 + IDT bit)
        if (!(g[5] & 0x80)) fault_err(11, vector * 8 + 2);
        if (type == 0x05) { // IDT task gate: the interrupt performs a task switch to the named TSS
            // the TSS must be named by a GDT selector, else #GP(selector)
            if (gsel & 4) fault_err(13, gsel & 0xFFFC);
            u8 td[8];
            read_desc_checked(gsel, td, 13);
            const u8 tss_type = td[5] & 0x1F;
            // must be an AVAILABLE 286 or 386 TSS: a busy one would be a recursive entry. #GP(sel)
            if (tss_type != 0x01 && tss_type != 0x09) fault_err(13, gsel & 0xFFFC);
            if (!(td[5] & 0x80)) fault_err(11, gsel & 0xFFFC); // not present: #NP(selector)
            // Error-code transfer is the final part of the task switch, after descriptor
            // qualification but before the new EIP limit check.
            task_switch(gsel, 1, regs.EIP, err >= 0, static_cast<u32>(err));
            return;
        }
        bool gate32 = (type == 0x0E || type == 0x0F); // 32-bit interrupt/trap gate
        bool is_trap = (type == 0x07 || type == 0x0F); // trap gates leave IF alone
        u32 goff = g[0] | (g[1] << 8);
        if (gate32) goff |= (g[6] << 16) | (static_cast<u32>(g[7]) << 24);
        u8 old_cpl = cpl(); // effective CPL: 3 while in V86
        bool from_v86 = regs.F.VM;
        u16 v_es = regs.ES, v_ds = regs.DS, v_fs = regs.FS, v_gs = regs.GS;
        u32 v86_flags = regs.F.pack();
        // the gate's target selector must be non-null, else #GP(0)
        if (!(gsel & 0xFFFC)) fault_err(13, 0);
        u8 cs_desc[8];
        read_desc_checked(gsel, cs_desc, 13);
        const u8 cs_ar = cs_desc[5];
        u8 new_dpl = (cs_ar >> 5) & 3;
        bool conforming = (cs_ar & 0x1C) == 0x1C; // S=1, executable, conforming
        // must be a code segment no less privileged than the interrupted context,
        // else #GP(selector).
        if (!(cs_ar & 0x10) || !(cs_ar & 0x08) || new_dpl > old_cpl) fault_err(13, gsel & 0xFFFC);
        if (!(cs_ar & 0x80)) fault_err(11, gsel & 0xFFFC); // not present: #NP(selector)
        // conforming code preserves CPL (no ring change, no stack switch); non-conforming drops to its DPL
        u8 new_cpl = conforming ? old_cpl : new_dpl;
        // A V86 interrupt must transfer to a non-conforming, DPL-0 segment (it always drops to CPL 0).
        if (regs.F.VM && (conforming || new_dpl != 0)) fault_err(13, gsel & 0xFFFC);
        // the entry point must lie inside the target segment, else #GP(0)
        { u32 cs_lim = cs_desc[0] | (cs_desc[1] << 8) | ((cs_desc[6] & 0x0F) << 16);
          if (cs_desc[6] & 0x80) cs_lim = (cs_lim << 12) | 0xFFF;
          if ((gate32 ? goff : (goff & 0xFFFF)) > cs_lim) fault_err(13, 0); }
        const u16 target_cs = (gsel & 0xFFFC) | new_cpl;
        const SEGD target_cs_cache = descriptor_cache(target_cs, cs_desc);
        const u32 old_esp = regs.ESP;
        const u16 old_ss = regs.SS;
        const bool stack_switch = new_cpl < old_cpl;
        u32 frame_esp = regs.ESP;
        u16 frame_ss_sel = regs.SS;
        SEGD frame_ss_cache = segd[SEG_SS];
        u8 frame_ss_access = 1;
        if (stack_switch) { // target stack is validated and Accessed before its first frame write
            load_tss_stack(new_cpl, frame_esp, frame_ss_sel, frame_ss_cache, frame_ss_access);
            mark_accessed(frame_ss_sel, frame_ss_access);
        }
        // The frame is written at the target privilege. Each push writes memory immediately,
        // so earlier pushes stand if a later one faults.
        set_access_cpl(new_cpl);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (flag_profile) [[unlikely]]
            flag_profile->read(FP_ALL, flag_consumer::materialize);
#endif

        const auto frame_push32 = [&](u32 value) {
            staged_stack_push(frame_ss_cache, frame_esp, value);
        };
        const auto frame_push16 = [&](u16 value) {
            staged_stack_push(frame_ss_cache, frame_esp, value);
        };
        if (gate32) {
            if (from_v86) { frame_push32(v_gs); frame_push32(v_fs); frame_push32(v_ds); frame_push32(v_es); }
            if (stack_switch) { frame_push32(old_ss); frame_push32(old_esp); }
            // The interrupt frame additionally carries RF and, when the interrupted context was
            // V86, VM, neither of which PUSHFD ever stores.
            u32 saved_flags = from_v86 ? ((v86_flags & (traits::eflags_mask32 | 0x00030000u)) | 0x0002u)
                                       : ((regs.F.pack() & (traits::eflags_mask32 | 0x00010000u)) | 0x0002u);
            // A 386 fault marks its saved EFLAGS image with RF so an IRET can restart the
            // faulting instruction without immediately re-triggering an instruction breakpoint.
            if (fault_event) saved_flags |= 0x00010000u;
            frame_push32(saved_flags);
            frame_push32(regs.CS);
            frame_push32(regs.EIP);
            if (err >= 0) frame_push32(static_cast<u32>(err));
        } else {
            if (from_v86) { frame_push16(v_gs); frame_push16(v_fs); frame_push16(v_ds); frame_push16(v_es); }
            if (stack_switch) { frame_push16(old_ss); frame_push16(static_cast<u16>(old_esp)); }
            frame_push16(from_v86 ? static_cast<u16>(v86_flags) : fget16());
            frame_push16(regs.CS);
            frame_push16(regs.IP);
            if (err >= 0) frame_push16(static_cast<u16>(err));
        }
        // Loading CS occurs after the frame writes. Its Accessed-bit update may itself fault; in
        // that case the frame writes stand but no visible/hidden register state has changed.
        mark_accessed(target_cs, cs_desc);
        clear_access_cpl();
        if (stack_switch) {
            regs.SS = frame_ss_sel;
            segd[SEG_SS] = frame_ss_cache;
        }
        regs.ESP = frame_esp;
        if (from_v86) { // handler runs in protected mode: V86 data segments become null
            regs.F.VM = 0;
            regs.ES = regs.DS = regs.FS = regs.GS = 0;
            segd[SEG_ES] = segd[SEG_DS] = segd[SEG_FS] = segd[SEG_GS] = {0, 0, false};
        }
        if (!is_trap) regs.F.IF = 0;
        regs.F.TF = 0;
        regs.F.RF = 0;
        rf_pending_clear = false;
        regs.F.NT = 0; // interrupt/trap-gate delivery clears NT (else the handler's IRET would task-switch)
        regs.CS = target_cs;
        segd[SEG_CS] = target_cs_cache;
        regs.EIP = gate32 ? goff : (goff & 0xFFFF);
        native_mask_refresh();
        if (sw) charge_instruction_extra(stack_switch ? 42 - 11 : 25 - 11);
        d.cyc += 71;
        return;
    }
    // real mode: vector is latched BEFORE the frame pushes (the frame may overwrite the IVT entry)
    u32 va = (traits::isa286 ? regs.IDTR.base : 0) + static_cast<u32>(vector) * 4;
    u16 new_ip = phys_r16(va & traits::addr_mask);
    u16 new_cs = phys_r16((va + 2) & traits::addr_mask);
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]]
        flag_profile->read(FP_ALL, flag_consumer::materialize);
#endif

    if constexpr (traits::isa386) {
        const SEGD stack_cache = segd[SEG_SS];
        u32 frame_esp = regs.ESP;
        staged_stack_push(stack_cache, frame_esp, fget16());
        staged_stack_push(stack_cache, frame_esp, regs.CS);
        staged_stack_push(stack_cache, frame_esp, regs.IP);
        set_seg(SEG_CS, new_cs);
        regs.ESP = frame_esp;
        regs.IP = new_ip;
        regs.F.IF = 0;
        regs.F.TF = 0;
    } else {
        push16(fget16());
        regs.F.IF = 0;
        regs.F.TF = 0;
        push16(regs.CS);
        push16(regs.IP);
        regs.IP = new_ip;
        set_seg(SEG_CS, new_cs);
    }
    d.cyc += 51;
}

template<variants V>
typename core<V>::ex_type core<V>::exception_type_of(u8 vector) {
    switch (vector) {
        case 8: return ET_DOUBLE_FAULT;
        case 14: return ET_PAGE_FAULT;
        case 0: case 10: case 11: case 12: case 13: return ET_CONTRIBUTORY; // #DE #TS #NP #SS #GP
        default: return ET_BENIGN;
    }
}

template<variants V>
i32 core<V>::begin_fault_delivery(u8 vector) {
#if defined(PC_MEMORY_TIMING)
    if (memory_observer) memory_observer->fault();
#endif
    const ex_type type = exception_type_of(vector);
    if (d.delivering) {
        // A fault raised while another exception's frame is being built: most combinations are
        // simply delivered; a page fault taken while pushing a #GP frame is ordinary demand
        // paging, and after its handler returns the instruction restarts and faults again. Only
        // the combinations Intel calls unresolvable become #DF, and a fault during #DF delivery
        // is the triple fault that shuts the CPU down.
        if (last_exception_type == ET_DOUBLE_FAULT) return -1;
        static constexpr bool deliverable[3][3] = {
            {true, true, true}, // first was benign
            {true, false, true}, // first was contributory: a second contributory is unresolvable
            {true, false, false}, // first was a page fault: contributory or another page fault is
        };
        if (type != ET_DOUBLE_FAULT && !deliverable[last_exception_type][type]) {
            last_exception_type = ET_DOUBLE_FAULT;
            return 8;
        }
    }
    last_exception_type = type;
    return vector;
}

template<variants V>
void core<V>::restore_restart_regs() {
    ci_fault_rep_batch.abandon();
    if (native_executing && !d.delivering && restart_eip_only) start_regs.CS = regs.CS;
    if (restart_eip_only) {
        regs.CS = start_regs.CS;
        regs.EIP = start_regs.EIP;
        start_regs.CS = regs.CS;
        start_regs.EIP = regs.EIP;
        restart_eip_only = true;
        return;
    }
    const bool mapping_changed = regs.CR3 != start_regs.CR3 ||
                                 ((regs.CR0 ^ start_regs.CR0) & 0x80000000u);
    regs = start_regs;
    if (mapping_changed) flush_tlb();
    native_mask_refresh();
}

template<variants V>
void core<V>::apply_native_top_adjust() {
    if (!native_top_adjust) return;
    fpu.top = static_cast<u8>((fpu.top + native_top_adjust) & 7);
    native_top_adjust = 0;
}

#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
static_assert(offsetof(REGS, ECX) == offsetof(REGS, EAX) + 4);
static_assert(offsetof(REGS, EDX) == offsetof(REGS, EAX) + 8);
static_assert(offsetof(REGS, EBX) == offsetof(REGS, EAX) + 12);
static_assert(offsetof(REGS, ESP) == offsetof(REGS, EAX) + 16);
static_assert(offsetof(REGS, EBP) == offsetof(REGS, EAX) + 20);
static_assert(offsetof(REGS, ESI) == offsetof(REGS, EAX) + 24);
static_assert(offsetof(REGS, EDI) == offsetof(REGS, EAX) + 28);

#if !defined(PC_CI_NATIVE_GPR_PIN_CALLER)
__attribute__((naked, noinline)) static void x86_gpr_pin_capture(u32 *) {
    asm volatile(
        "stp w21, w22, [x0, #0]\n\t"
        "stp w23, w24, [x0, #8]\n\t"
        "stp w25, w26, [x0, #16]\n\t"
        "stp w27, w28, [x0, #24]\n\t"
        "ret");
}
#endif

template<variants V>
void core<V>::native_gpr_pin_fault_publish(bool relinquish) {
#if defined(PC_CI_NATIVE_GPR_PIN_CALLER)
    if (native_gpr_pins_live) {
        fprintf(stderr, "x86 caller-saved GPR pins reached C fault path while still live\n");
        abort();
    }
#else
    if (native_gpr_pins_live) {
        x86_gpr_pin_capture(&regs.EAX);
        if (relinquish) native_gpr_pins_live = false;
    }
    // siglongjmp restores the complete callee-saved bank.
#endif
}
#endif

template<variants V>
void core<V>::fault(u8 vector) {
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    native_gpr_pin_fault_publish();
#endif
    apply_native_top_adjust();
    const i32 deliver = begin_fault_delivery(vector);
    if (deliver < 0) { // triple fault
        X86_UNEMULATED("triple fault: vector %u raised while delivering another fault. The CPU is "
                       "shutting down and will execute nothing further", vector);
        shutdown = true;
        halted = true;
        X86_FAULT_LONGJMP(active_fault_context());
    }
    vector = static_cast<u8>(deliver);
    restore_restart_regs(); // 286 faults are restartable (memory writes stand)
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (fault_log_file) [[unlikely]] fault_note(vector, 0, 0, false);
#endif
    // PM: contributory faults carry an error code (0 here -- no selector attribution yet)
    bool has_err = traits::isa386 && (regs.CR0 & 1) &&
                   (vector == 8 || (vector >= 10 && vector <= 14) || vector == 17);
    if (guest_exception) [[unlikely]] guest_exception(bus_ptr, vector, has_err ? 0 : -1, regs.EIP, 0);
    do_interrupt(vector, has_err ? 0 : -1, false, true);
    last_exception_type = ET_BENIGN;
    d.delivering = false;
    X86_FAULT_LONGJMP(active_fault_context());
}

template<variants V>
void core<V>::fault_err(u8 vector, u16 err) {
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    native_gpr_pin_fault_publish();
#endif
    apply_native_top_adjust();
    const i32 deliver = begin_fault_delivery(vector);
    if (deliver < 0) { // triple fault
        X86_UNEMULATED("triple fault: vector %u (err %04x) raised while delivering another fault. "
                       "The CPU is shutting down and will execute nothing further", vector, err);
        shutdown = true;
        halted = true;
        X86_FAULT_LONGJMP(active_fault_context());
    }
    if (deliver == 8) { vector = 8; err = 0; } // escalated: #DF carries a zero error code
    restore_restart_regs();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (fault_log_file) [[unlikely]] fault_note(vector, err, 0, false);
#endif
    if (guest_exception) [[unlikely]] guest_exception(bus_ptr, vector, err, regs.EIP, 0);
    do_interrupt(vector, static_cast<i32>(err), false, true);
    last_exception_type = ET_BENIGN;
    d.delivering = false;
    X86_FAULT_LONGJMP(active_fault_context());
}

template<variants V>
void core<V>::pf(u32 lin, bool write, bool user, u32 present) {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (native_lockstep && native_lockstep->replaying) {
        const u32 pde_a = (regs.CR3 & 0xFFFFF000u) + ((lin >> 22) << 2);
        const u32 pde = native_lockstep_page_read32(pde_a, false);
        const u32 pte_a = large_page(pde) ? pde_a : (pde & 0xFFFFF000u) + (((lin >> 12) & 0x3FFu) << 2);
        const u32 pte = large_page(pde) ? pde : (pde & 1) ? native_lockstep_page_read32(pte_a, false) : 0;
        const auto &te = tlb[(lin >> 12) & 2047];
        fprintf(stderr,
                "[x86-native-lockstep] shadow #PF insn=%u eip=%08x lin=%08x err=%u "
                "cr3=%08x pde@%08x=%08x pte@%08x=%08x "
                "tlb{%08x,%08x,%08x,%08x,%02x} ecx=%08x edi=%08x\n",
                native_lockstep_retired_hint, regs.EIP, lin,
                (present & 9u) | (write ? 2u : 0u) | (user ? 4u : 0u),
                regs.CR3, pde_a, pde, pte_a, pte, te.tag, te.physical_page,
                te.pte_address, te.user_tag, te.permissions, regs.ECX, regs.EDI);
    }
#endif
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    native_gpr_pin_fault_publish();
#endif
    apply_native_top_adjust();
    const i32 deliver = begin_fault_delivery(14);
    if (deliver < 0) { // triple fault
        X86_UNEMULATED("triple fault: #PF at %08x raised while delivering another fault. The CPU is "
                       "shutting down and will execute nothing further", lin);
        shutdown = true;
        halted = true;
        X86_FAULT_LONGJMP(active_fault_context());
    }
    if (deliver == 8) { // escalated: CR2 still publishes, but a #DF frame is delivered instead
        restore_restart_regs();
        regs.CR2 = lin;
        do_interrupt(8, 0, false, true);
        last_exception_type = ET_BENIGN;
        d.delivering = false;
        X86_FAULT_LONGJMP(active_fault_context());
    }
    restore_restart_regs();
    regs.CR2 = lin;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (fault_log_file) [[unlikely]]
        fault_note(14, (present & 9) | (write ? 2 : 0) | (user ? 4 : 0), lin, true);
#endif
    if (guest_exception) [[unlikely]]
        guest_exception(bus_ptr, 14, static_cast<i32>((present & 9) | (write ? 2 : 0) | (user ? 4 : 0)),
                        regs.EIP, lin);
    do_interrupt(14, static_cast<i32>((present & 9) | (write ? 2 : 0) | (user ? 4 : 0)),
                 false, true);
    last_exception_type = ET_BENIGN;
    d.delivering = false;
    X86_FAULT_LONGJMP(active_fault_context());
}

template<variants V>
void core<V>::fault_keep_flags(u8 vector) {
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    native_gpr_pin_fault_publish();
#endif
    FLAGS_t f = regs.F;
    restore_restart_regs();
    regs.F = f;
    native_mask_refresh();
    if (guest_exception) [[unlikely]] guest_exception(bus_ptr, vector, -1, regs.EIP, 0);
    do_interrupt(vector, -1, false, true);
    d.delivering = false;
    X86_FAULT_LONGJMP(active_fault_context());
}

template<variants V>
void core<V>::checkpoint() {
    u32 eip = start_regs.EIP;
    start_regs = regs;
    restart_eip_only = false;
    // Restart still points at the instruction (including prefixes), even when a
    // 32-bit REP crosses a 64K boundary in a 386 code segment.
    if (traits::isa386) start_regs.EIP = eip;
    else start_regs.IP = static_cast<u16>(eip);
}

template<variants V>
void core<V>::szp8(u8 val) {
    regs.F.SF = (val >> 7) & 1;
    regs.F.ZF = val == 0;
    regs.F.PF = val;
}

template<variants V>
void core<V>::szp16(u16 val) {
    regs.F.SF = (val >> 15) & 1;
    regs.F.ZF = val == 0;
    regs.F.PF = static_cast<u8>(val);
}

template<variants V>
void core<V>::szp32(u32 val) {
    regs.F.SF = (val >> 31) & 1;
    regs.F.ZF = val == 0;
    regs.F.PF = static_cast<u8>(val);
}

template<variants V>
template<typename T>
typename core<V>::template alu_result<T> core<V>::calculate_alu(u32 op, T a, T b) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile && (op == ALU_adc || op == ALU_sbb)) [[unlikely]]
        flag_profile->read(FP_CF, flag_consumer::carry);
#endif

    using wide_type = std::conditional_t<sizeof(T) == 4, u64, u32>;
    constexpr u32 bits = sizeof(T) * 8;
    constexpr T sign = static_cast<T>(T{1} << (bits - 1));
    const wide_type carry = regs.F.CF;
    wide_type r;
    switch (op) {
        case ALU_add: r = static_cast<wide_type>(a) + b; break;
        case ALU_adc: r = static_cast<wide_type>(a) + b + carry; break;
        case ALU_sub:
        case ALU_cmp: r = static_cast<wide_type>(a) - b; break;
        case ALU_sbb: r = static_cast<wide_type>(a) - b - carry; break;
        case ALU_or: r = a | b; break;
        case ALU_and: r = a & b; break;
        case ALU_xor: r = a ^ b; break;
        default: r = 0; break;
    }
    alu_result<T> pending{};
    pending.value = static_cast<T>(r);
    switch (op) {
        case ALU_add:
        case ALU_adc:
            pending.CF = (r >> bits) & 1;
            pending.OF = ((a ^ pending.value) & (b ^ pending.value) & sign) != 0;
            pending.AF = ((a ^ b ^ pending.value) & 0x10) != 0;
            break;
        case ALU_sub:
        case ALU_sbb:
        case ALU_cmp:
            pending.CF = (r >> bits) & 1;
            pending.OF = ((a ^ b) & (a ^ pending.value) & sign) != 0;
            pending.AF = ((a ^ b ^ pending.value) & 0x10) != 0;
            break;
        default:
            break;
    }
    pending.SF = (pending.value & sign) != 0;
    pending.ZF = pending.value == 0;
    pending.PF = static_cast<u8>(pending.value);
    return pending;
}

template<variants V>
template<typename T>
void core<V>::commit_alu(const alu_result<T> &result, u32 op, u8 profile_mask) {
    commit_alu_flags(result, op, profile_mask, regs.F);
}

template<variants V>
template<typename T>
void core<V>::commit_alu_flags(const alu_result<T> &result, u32 op, u8 profile_mask,
                              FLAGS_t &flags) {
    flags.CF = result.CF;
    flags.PF = result.PF;
    flags.AF = result.AF;
    flags.ZF = result.ZF;
    flags.SF = result.SF;
    flags.OF = result.OF;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]] {
        static constexpr flag_producer producers[] = {
            flag_producer::add, flag_producer::logic_test, flag_producer::adc,
            flag_producer::sbb, flag_producer::logic_test, flag_producer::sub_cmp,
            flag_producer::logic_test, flag_producer::sub_cmp,
        };
        flag_profile->write(profile_mask, producers[op]);
    }
#endif

}

template<variants V>
u32 core<V>::alu32(u32 op, u32 a, u32 b, u8 profile_mask) {
    const auto result = calculate_alu<u32>(op, a, b);
    commit_alu(result, op, profile_mask);
    return result.value;
}

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
// SHL/SHR/SAR clear AF, as Intel's current cores do, where the P6 model, and Zen, sets it.
static bool shift_af_zero() { static const bool zero = test_env("X86_SHIFT_AF_ZERO") != nullptr; return zero; }
#else
static constexpr bool shift_af_zero() { return false; }
#endif
template<variants V>
u32 core<V>::shift32(u32 op, u32 val, u32 count) {
    return shift32_flags(op, val, count, regs.F);
}

template<variants V>
u32 core<V>::shift32_flags(u32 op, u32 val, u32 count, FLAGS_t &flags) {
    count &= 0x1F;
    if (count == 0) return val;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile && (op == SH_rcl || op == SH_rcr)) [[unlikely]]
        flag_profile->read(FP_CF, flag_consumer::carry);
#endif

    u32 res = val;
    switch (op) {
        case SH_rol:
            res = (res << count) | (res >> (32 - count));
            flags.CF = res & 1;
            flags.OF = ((res >> 31) ^ flags.CF) & 1;
            break;
        case SH_ror:
            res = (res >> count) | (res << (32 - count));
            flags.CF = (res >> 31) & 1;
            flags.OF = ((res >> 31) ^ (res >> 30)) & 1;
            break;
        case SH_rcl:
            for (u32 i = 0; i < count; i++) {
                u32 c = flags.CF;
                flags.CF = (res >> 31) & 1;
                res = (res << 1) | c;
            }
            flags.OF = ((res >> 31) ^ flags.CF) & 1;
            break;
        case SH_rcr:
            for (u32 i = 0; i < count; i++) {
                u32 c = flags.CF;
                flags.CF = res & 1;
                res = (res >> 1) | (c << 31);
            }
            flags.OF = ((res >> 31) ^ (res >> 30)) & 1;
            break;
        case SH_setmo:
        case SH_shl:
            flags.CF = (res >> (32 - count)) & 1;
            res <<= count;
            flags.OF = (((res >> 31) & 1) ^ flags.CF) & 1; // result MSB ^ CF (all counts)
            flags.AF = !shift_af_zero(); // 386 shifts leave AF set
            flags.SF = (res >> 31) & 1;
            flags.ZF = res == 0;
            flags.PF = static_cast<u8>(res);
            break;
        case SH_shr:
            flags.CF = (res >> (count - 1)) & 1;
            flags.OF = (count == 1) ? ((res >> 31) & 1) : 0;
            res >>= count;
            flags.AF = !shift_af_zero();
            flags.SF = (res >> 31) & 1;
            flags.ZF = res == 0;
            flags.PF = static_cast<u8>(res);
            break;
        case SH_sar:
            flags.CF = (static_cast<i32>(res) >> (count - 1)) & 1;
            res = static_cast<u32>(static_cast<i32>(res) >> count);
            flags.OF = 0;
            flags.AF = !shift_af_zero();
            flags.SF = (res >> 31) & 1;
            flags.ZF = res == 0;
            flags.PF = static_cast<u8>(res);
            break;
        default: break;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]] {
        const bool rotate = op <= SH_rcr;
        flag_profile->write(rotate ? static_cast<u8>(FP_CF | FP_OF) : FP_ALL,
                            rotate ? flag_producer::rotate : flag_producer::shift);
    }
#endif

    return res;
}

template<variants V>
u8 core<V>::alu8(u32 op, u8 a, u8 b, u8 profile_mask) {
    const auto result = calculate_alu<u8>(op, a, b);
    commit_alu(result, op, profile_mask);
    return result.value;
}

template<variants V>
u16 core<V>::alu16(u32 op, u16 a, u16 b, u8 profile_mask) {
    const auto result = calculate_alu<u16>(op, a, b);
    commit_alu(result, op, profile_mask);
    return result.value;
}

template<variants V>
u8 core<V>::shift8(u32 op, u8 val, u32 count) {
    return shift8_flags(op, val, count, regs.F);
}

template<variants V>
u8 core<V>::shift8_flags(u32 op, u8 val, u32 count, FLAGS_t &flags) {
    if (op == SH_setmo && traits::isa286) op = SH_shl; // SETMO is 808x-only
    // 8086: count NOT masked (286+ masks to 31); flags untouched when count == 0
    if (count == 0 && op != SH_setmo) return val;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile && (op == SH_rcl || op == SH_rcr)) [[unlikely]]
        flag_profile->read(FP_CF, flag_consumer::carry);
#endif

    u8 res = val;
    switch (op) {
        case SH_rol:
            for (u32 i = 0; i < count; i++) { res = (res << 1) | (res >> 7); }
            flags.CF = res & 1;
            flags.OF = ((res >> 7) ^ flags.CF) & 1;
            break;
        case SH_ror:
            for (u32 i = 0; i < count; i++) { res = (res >> 1) | (res << 7); }
            flags.CF = (res >> 7) & 1;
            flags.OF = ((res >> 7) ^ (res >> 6)) & 1;
            break;
        case SH_rcl:
            for (u32 i = 0; i < count; i++) {
                u8 c = flags.CF;
                flags.CF = (res >> 7) & 1;
                res = (res << 1) | c;
            }
            flags.OF = ((res >> 7) ^ flags.CF) & 1;
            break;
        case SH_rcr:
            for (u32 i = 0; i < count; i++) {
                u8 c = flags.CF;
                flags.CF = res & 1;
                res = (res >> 1) | (c << 7);
            }
            flags.OF = ((res >> 7) ^ (res >> 6)) & 1;
            break;
        case SH_shl:
            for (u32 i = 0; i < count; i++) {
                flags.CF = (res >> 7) & 1;
                res <<= 1;
                flags.OF = (((res >> 7) & 1) ^ flags.CF) & 1;
            }
            if constexpr (traits::byte_shift_carry_recirc) if (count > 8) {
                // 386 two-stage barrel shifter: the byte lane recirculates every 8 counts, so at
                // count 16/24 CF is bit0 again (same bit as count 8); in between it shifts zeros
                flags.CF = ((count & 7) == 0) ? (val & 1) : 0;
                flags.OF = flags.CF;
            }
            flags.AF = traits::isa386 ? !shift_af_zero() : (count > 0 && (res & 0x10) != 0);
            flags.SF = (res >> 7) & 1;
            flags.ZF = res == 0;
            flags.PF = static_cast<u8>(res);
            break;
        case SH_shr:
            for (u32 i = 0; i < count; i++) {
                flags.CF = res & 1;
                flags.OF = (res >> 7) & 1; // MSB before this step; 0 after the first step
                res >>= 1;
            }
            if constexpr (traits::byte_shift_carry_recirc) if (count > 8) // 386 lane recirculation
                flags.CF = ((count & 7) == 0) ? ((val >> 7) & 1) : 0;
            flags.AF = traits::isa286 ? 1 : 0; // 286 non-add internal ops leave AF set
            flags.SF = (res >> 7) & 1;
            flags.ZF = res == 0;
            flags.PF = static_cast<u8>(res);
            break;
        case SH_setmo: // undocumented: result = all-ones if count, flags as OR
            res = 0xFF;
            flags.CF = 0;
            flags.OF = 0;
            flags.AF = 0;
            flags.SF = (res >> 7) & 1;
            flags.ZF = res == 0;
            flags.PF = static_cast<u8>(res);
            break;
        case SH_sar:
            for (u32 i = 0; i < count; i++) {
                flags.CF = res & 1;
                res = (res >> 1) | (res & 0x80);
            }
            flags.OF = 0;
            flags.AF = traits::isa286 ? 1 : 0;
            flags.SF = (res >> 7) & 1;
            flags.ZF = res == 0;
            flags.PF = static_cast<u8>(res);
            break;
        default: break;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]] {
        const bool rotate = op <= SH_rcr;
        flag_profile->write(rotate ? static_cast<u8>(FP_CF | FP_OF) : FP_ALL,
                            rotate ? flag_producer::rotate : flag_producer::shift);
    }
#endif

    return res;
}

template<variants V>
u16 core<V>::shift16(u32 op, u16 val, u32 count) {
    return shift16_flags(op, val, count, regs.F);
}

template<variants V>
u16 core<V>::shift16_flags(u32 op, u16 val, u32 count, FLAGS_t &flags) {
    if (op == SH_setmo && traits::isa286) op = SH_shl;
    if (count == 0 && op != SH_setmo) return val;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile && (op == SH_rcl || op == SH_rcr)) [[unlikely]]
        flag_profile->read(FP_CF, flag_consumer::carry);
#endif

    u16 res = val;
    switch (op) {
        case SH_rol:
            for (u32 i = 0; i < count; i++) { res = (res << 1) | (res >> 15); }
            flags.CF = res & 1;
            flags.OF = ((res >> 15) ^ flags.CF) & 1;
            break;
        case SH_ror:
            for (u32 i = 0; i < count; i++) { res = (res >> 1) | (res << 15); }
            flags.CF = (res >> 15) & 1;
            flags.OF = ((res >> 15) ^ (res >> 14)) & 1;
            break;
        case SH_rcl:
            for (u32 i = 0; i < count; i++) {
                u16 c = flags.CF;
                flags.CF = (res >> 15) & 1;
                res = (res << 1) | c;
            }
            flags.OF = ((res >> 15) ^ flags.CF) & 1;
            break;
        case SH_rcr:
            for (u32 i = 0; i < count; i++) {
                u16 c = flags.CF;
                flags.CF = res & 1;
                res = (res >> 1) | (c << 15);
            }
            flags.OF = ((res >> 15) ^ (res >> 14)) & 1;
            break;
        case SH_shl:
            for (u32 i = 0; i < count; i++) {
                flags.CF = (res >> 15) & 1;
                res <<= 1;
                flags.OF = (((res >> 15) & 1) ^ flags.CF) & 1;
            }
            flags.AF = traits::isa386 ? !shift_af_zero() : (count > 0 && (res & 0x10) != 0);
            flags.SF = (res >> 15) & 1;
            flags.ZF = res == 0;
            flags.PF = static_cast<u8>(res);
            break;
        case SH_shr:
            for (u32 i = 0; i < count; i++) {
                flags.CF = res & 1;
                flags.OF = (res >> 15) & 1;
                res >>= 1;
            }
            flags.AF = traits::isa286 ? 1 : 0;
            flags.SF = (res >> 15) & 1;
            flags.ZF = res == 0;
            flags.PF = static_cast<u8>(res);
            break;
        case SH_setmo:
            res = 0xFFFF;
            flags.CF = 0;
            flags.OF = 0;
            flags.AF = 0;
            flags.SF = (res >> 15) & 1;
            flags.ZF = res == 0;
            flags.PF = static_cast<u8>(res);
            break;
        case SH_sar:
            for (u32 i = 0; i < count; i++) {
                flags.CF = res & 1;
                res = (res >> 1) | (res & 0x8000);
            }
            flags.OF = 0;
            flags.AF = traits::isa286 ? 1 : 0;
            flags.SF = (res >> 15) & 1;
            flags.ZF = res == 0;
            flags.PF = static_cast<u8>(res);
            break;
        default: break;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]] {
        const bool rotate = op <= SH_rcr;
        flag_profile->write(rotate ? static_cast<u8>(FP_CF | FP_OF) : FP_ALL,
                            rotate ? flag_producer::rotate : flag_producer::shift);
    }
#endif

    return res;
}

template<variants V>
u32 core<V>::step() {
    const i32 reason = X86_FAULT_SETJMP(fault_jmp);
    if (reason == 1) return finish_fault_step();
    if (reason == 2) return interrupted_step_cycles();
    if (reason == 3) native_finish_host_mmu_bail();
    const u32 consumed = step_unchecked();
    service_requested_reset();
    return consumed;
}

template<variants V>
void core<V>::native_finish_host_mmu_bail() {
    restore_ci_source_store_successor();
#if defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)
    native_fault_resume_entry_top_valid = false;
#endif
    if (native_store_promotion_count) native_drain_store_promotions();
#if defined(EMUSYNE_X64_PARA)
    if (native_source_exit_pending) host_mmu_clear_source_exit();
#endif
    bool handled = false;
    if (native_interrupt_stop) {
        handled = true;
        native_interrupt_stop = false;
    }
    if (native_checked_memory_site_owner) {
        handled = true;
        native_checked_memory_land_pending++;
        auto *const owner = native_checked_memory_site_owner;
        const u32 cell = native_checked_memory_site_cell;
        native_checked_memory_site_owner = nullptr;
        native_checked_memory_site_cell = UINT32_MAX;
        native_promote_checked_memory_site(*owner, cell);
    }
    if (native_code_write_land_pending) {
        handled = true;
        native_code_write_land_pending = false;
        native_checked_write_land_pending++;
    }
    if (native_checked_write_pending || native_checked_write_site_owner) {
        handled = true;
        native_checked_write_land_pending++;
        void *const artifact = native_checked_write_pending;
        auto *const owner = native_checked_write_site_owner;
        const u32 cell = native_checked_write_pending_cell;
        native_checked_write_pending = nullptr;
        native_checked_write_site_owner = nullptr;
        native_checked_write_pending_cell = UINT32_MAX;
        if (owner && owner->valid && owner->instruction_slot(cell))
            promote_ci_checked_write(*owner, cell);
        if (artifact) native_promote_checked_write(artifact, cell);
    }
    if (native_checked_memory_pending) {
        handled = true;
        native_checked_memory_land_pending++;
        void *const artifact = native_checked_memory_pending;
        native_checked_memory_pending = nullptr;
        native_promote_checked_memory(artifact);
    }
    if (!handled && active_cached_block && active_cached_block->valid &&
        active_cached_block->no_host_mmu) {
        handled = true;
        native_publish_dispatch(*active_cached_block);
    }
    if (!handled) {
        native_checked_memory_land_missing++;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if constexpr (host_dispatch)
            if (host_dispatch_invalidate_all) host_dispatch_invalidate_all(bus_ptr);
#endif
    }
    if (native_code_write_ci_resume_pending || native_memory_reflect_ci_resume_pending) {
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        if (!native_executing) {
            assert(cached_chain_retired >= cached_chain_settled_cells);
            cached_chain_retired -= cached_chain_settled_cells;
        }
        cached_chain_settled_cells = native_burst_ci_cell;
#endif
        cached_chain_settled_cycles = native_settle_prefix;
        const auto *owner = static_cast<decoded_block *>(native_burst_ci);
        if (owner && owner->region_data()) {
            const auto &site = owner->region_data()->sites[native_burst_ci_cell];
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            cached_chain_settled_cells = site.local_retired;
#endif
            cached_chain_settled_cycles = site.local_cycles;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            if (native_executing) cached_chain_retired += native_fault_region_retired;
#endif
        }
        if (native_executing) cycles -= cached_chain_settled_cycles;
    }
    executing_cell = nullptr;
    native_executing = false;
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
    native_fault_pins_published = false;
#endif
    native_settle_dynamic = 0;
    native_fault_artifact = nullptr;
}

template<variants V>
u32 core<V>::modeled_x87_cycles() const {
    if constexpr (!traits::timing_p5 && !traits::timing_p6) return 10;

    const u8 op = d.opcode;
    const u8 modrm = d.modrm;
    const u8 rf = (modrm >> 3) & 7;
    constexpr u32 divide = 19;
    constexpr u32 square_root = 35;
    const auto arithmetic = [&](bool integer) {
        switch (rf) {
            case X87::OP_add:
            case X87::OP_sub:
            case X87::OP_subr:
                return traits::timing_p6 ? 1u : integer ? 6u : 3u;
            case X87::OP_mul:
                return traits::timing_p6 ? integer ? 1u : 2u : integer ? 6u : 3u;
            case X87::OP_div:
            case X87::OP_divr:
                return integer ? divide + 3 : divide;
            case X87::OP_cmp:
            case X87::OP_cmpp:
                return traits::timing_p6 ? 1u : integer ? 4u : 1u;
            default:
                return 1u;
        }
    };

    if (!d.ea_is_reg) {
        if (op == 0xD8 || op == 0xDC) return arithmetic(false);
        if (op == 0xDA || op == 0xDE) return arithmetic(true);
        switch (op) {
            case 0xD9:
                if (rf == 0) return 1; // FLD m32
                if (rf == 2 || rf == 3) return 2; // FST(P) m32
                if (rf == 4 || rf == 6) return traits::timing_p6 ? 70 : 80;
                if (rf == 5) return traits::timing_p6 ? 10 : 8;
                return 2;
            case 0xDB:
                if (rf == 0) return traits::timing_p6 ? 1 : 3;
                if (rf == 2 || rf == 3) return traits::timing_p6 ? 2 : 6;
                if (rf == 5 || rf == 7) return 3;
                return 2;
            case 0xDD:
                if (rf == 0) return 1;
                if (rf == 2 || rf == 3) return 2;
                if (rf == 4 || rf == 6) return traits::timing_p6 ? 100 : 120;
                return 2;
            case 0xDF:
                if (rf == 0 || rf == 5) return traits::timing_p6 ? 1 : 3;
                if (rf == 2 || rf == 3 || rf == 7) return traits::timing_p6 ? 2 : 6;
                if (rf == 4) return traits::timing_p6 ? 38 : 53;
                if (rf == 6) return traits::timing_p6 ? 165 : 151;
                return 2;
            default:
                return 1;
        }
    }

    if (op == 0xD8 || op == 0xDC || op == 0xDE) return arithmetic(false);
    if (op == 0xDA) return 1; // FUCOMPP
    if (op == 0xDD) return 1; // FFREE/FST/FUCOM
    if (op == 0xDF) {
        if constexpr (traits::isa686)
            if (modrm >= 0xE8 && modrm <= 0xF7) return 1; // FUCOMIP/FCOMIP
        return traits::timing_p6 ? 7 : 6; // FNSTSW AX
    }
    if (op == 0xDB) {
        if (modrm == 0xE3) return traits::timing_p6 ? 13 : 17; // FNINIT
        if (modrm == 0xE2) return traits::timing_p6 ? 3 : 7; // FNCLEX
        return 1;
    }
    if (op != 0xD9) return 1;
    if (rf == 0 || rf == 1 || modrm == 0xD0) return 1;
    switch (modrm) {
        case 0xE0: case 0xE1: return 1; // FCHS/FABS
        case 0xE4: return 1; // FTST
        case 0xE5: return traits::timing_p6 ? 2 : 19;
        case 0xE8: case 0xE9: case 0xEA: case 0xEB:
        case 0xEC: case 0xED: case 0xEE:
            return traits::timing_p6 ? 2 : 5;
        case 0xF0: return traits::timing_p6 ? 66 : 56; // F2XM1
        case 0xF1: return 103; // FYL2X
        case 0xF2: return traits::timing_p6 ? 80 : 134; // FPTAN, input-dependent
        case 0xF3: return traits::timing_p6 ? 90 : 123; // FPATAN, input-dependent
        case 0xF4: return traits::timing_p6 ? 15 : 39; // FXTRACT
        case 0xF5: return traits::timing_p6 ? 33 : 45; // FPREM1
        case 0xF6: case 0xF7: return traits::timing_p6 ? 1 : 2;
        case 0xF8: return traits::timing_p6 ? 23 : 40; // FPREM
        case 0xF9: return 103; // FYL2XP1
        case 0xFA: return square_root;
        case 0xFB: return traits::timing_p6 ? 80 : 100; // FSINCOS, input-dependent
        case 0xFC: return traits::timing_p6 ? 30 : 15; // FRNDINT
        case 0xFD: return traits::timing_p6 ? 56 : 26; // FSCALE
        case 0xFE: case 0xFF:
            return traits::timing_p6 ? 65 : 82; // FSIN/FCOS, input-dependent
        default:
            return 1;
    }
}

template<variants V>
u32 core<V>::modeled_instruction_cycles(u32 legacy) const {
    if constexpr (!traits::timing_p5 && !traits::timing_p6) return legacy;

    const u8 op = d.opcode;
    const bool p6 = traits::timing_p6;
    if (op >= 0xD8 && op <= 0xDF) return modeled_x87_cycles();

    if (op <= 0x3D && (op & 7) <= 5) {
        const u8 form = op & 7;
        if (form >= 4 || d.ea_is_reg) return 1;
        return p6 ? 1 : form <= 1 ? 3 : 2;
    }
    if (op >= 0x40 && op <= 0x5F) return 1; // INC/DEC/PUSH/POP register
    if (op >= 0x70 && op <= 0x7F) return 2; // Jcc
    if (op >= 0xB0 && op <= 0xBF) return 1; // MOV register, immediate

    switch (op) {
        case 0x06: case 0x0E: case 0x16: case 0x1E: return 2; // PUSH segment
        case 0x07: case 0x17: case 0x1F: return 3; // POP segment
        case 0x27: case 0x2F: return 4; // DAA/DAS
        case 0x37: case 0x3F: return 3; // AAA/AAS
        case 0x60: return 11; // PUSHA
        case 0x61: return 9; // POPA
        case 0x62: return 7; // BOUND successful comparison
        case 0x63: return 9; // ARPL
        case 0x68: case 0x6A: return 1; // PUSH immediate
        case 0x69: case 0x6B: return p6 ? 1 : 9; // IMUL
        case 0x6C: case 0x6D: return d.rep ? 8 : 15; // INS
        case 0x6E: case 0x6F: return d.rep ? 8 : 14; // OUTS
        case 0x80: case 0x81: case 0x82: case 0x83:
            return d.ea_is_reg ? 1 : p6 ? 1 : 3;
        case 0x84: case 0x85: return d.ea_is_reg || p6 ? 1 : 2;
        case 0x86: case 0x87: return d.ea_is_reg ? 3 : p6 ? 20 : 16;
        case 0x88: case 0x89: case 0x8A: case 0x8B: return 1;
        case 0x8C: return d.ea_is_reg ? 2 : 9; // MOV r/m,Sreg
        case 0x8D: return 1;
        case 0x8E: return d.ea_is_reg ? 2 : 5; // MOV Sreg,r/m
        case 0x8F: return d.ea_is_reg || p6 ? 1 : 3;
        case 0x90: return 1;
        case 0x91: case 0x92: case 0x93: case 0x94:
        case 0x95: case 0x96: case 0x97:
            return 3;
        case 0x98: return p6 ? 1 : 3;
        case 0x99: return p6 ? 1 : 2;
        case 0x9A: return 4; // far CALL
        case 0x9B: return 4; // WAIT
        case 0x9C: return 4; // PUSHF
        case 0x9D: return 5; // POPF
        case 0x9E: case 0x9F: return 3; // SAHF/LAHF
        case 0xA0: case 0xA1: case 0xA2: case 0xA3: return 1;
        case 0xA4: case 0xA5: return d.rep ? 1 : p6 ? 1 : 4; // MOVS
        case 0xA6: case 0xA7: return p6 ? 1 : d.rep ? 4 : 5; // CMPS
        case 0xA8: case 0xA9: return 1; // TEST accumulator,immediate
        case 0xAA: case 0xAB: return d.rep ? 1 : p6 ? 1 : 3; // STOS
        case 0xAC: case 0xAD: return p6 ? 1 : d.rep ? 3 : 2; // LODS
        case 0xAE: case 0xAF: return p6 ? 2 : 4; // SCAS
        case 0xC0: case 0xC1: case 0xD0: case 0xD1:
        case 0xD2: case 0xD3:
            return d.ea_is_reg ? 1 : 3;
        case 0xC2: case 0xC3: return p6 ? 2 : 3;
        case 0xC4: case 0xC5: return 7; // LES/LDS
        case 0xC6: case 0xC7: return 1;
        case 0xC8: return legacy ? legacy : 14;
        case 0xC9: return 1;
        case 0xCA: case 0xCB: return 4; // RETF
        case 0xCC: return 61; // INT3
        case 0xF1: return 61; // INT1 (386+)
        case 0xCD: return 17; // INT
        case 0xCE: return 3; // INTO untaken
        case 0xCF: return 7; // IRET real mode
        case 0xD4: return 15; // AAM
        case 0xD5: return 14; // AAD
        case 0xD6: return 1; // SALC
        case 0xD7: return 5; // XLAT
        case 0xE0: case 0xE1: case 0xE2: return p6 ? 8 : 6;
        case 0xE3: return p6 ? 1 : 4;
        case 0xE4: case 0xE5: case 0xE6: case 0xE7: return 10;
        case 0xEC: case 0xED: case 0xEE: case 0xEF: return 8;
        case 0xF4: case 0xF5: case 0xF8: case 0xF9:
        case 0xFA: case 0xFB: case 0xFC: case 0xFD: return 2;
        case 0xE8: return 2;
        case 0xE9: case 0xEB: return 1;
        case 0xEA: return 3; // far JMP
        case 0xF6: case 0xF7: {
            const u8 subop = (d.modrm >> 3) & 7;
            if (subop <= 3) return d.ea_is_reg ? 1 : 3; // TEST/NOT/NEG
            if (subop <= 5) return p6 ? 1 : (op == 0xF6 ? 11 : 9);
            if (op == 0xF6) return p6 ? 12 : subop == 6 ? 17 : 22;
            return p6       ? (d.osize32 ? 37 : 21)
                      : d.osize32 ? (subop == 6 ? 41 : 46)
                                  : (subop == 6 ? 25 : 30);
        }
        case 0xFE: return d.ea_is_reg ? 1 : 3;
        case 0xFF: {
            const u8 subop = (d.modrm >> 3) & 7;
            if (subop <= 1) return d.ea_is_reg ? 1 : 3;
            if (subop == 2 || subop == 4) return 2;
            if (subop == 3) return 4; // far CALL m16:16/32
            if (subop == 5) return 3; // far JMP m16:16/32
            if (subop == 6) return d.ea_is_reg ? 1 : 2;
            return legacy;
        }
        case 0x0F:
            if constexpr (traits::isa686) {
                if (d.opcode2 >= 0x40 && d.opcode2 <= 0x4F)
                    return d.ea_is_reg ? 1 : 2; // CMOVcc
                if (p6_hint_nop_0f(d.opcode2)) return 1; // NOP Ev reads nothing
                if (d.opcode2 == 0x30 || d.opcode2 == 0x32) return 8; // WRMSR/RDMSR
                if (d.opcode2 == 0x33) return 6; // RDPMC
                if (d.opcode2 == 0x34 || d.opcode2 == 0x35) return 6; // SYSENTER/SYSEXIT
                if constexpr (traits::isa_mmx) {
                    const u8 o = d.opcode2;
                    if (original_mmx_0f(o))
                        return (o == 0xD5 || o == 0xE5 || o == 0xF5) ? 3
                               : d.ea_is_reg                            ? 1 : 2;
                }
                if constexpr (traits::isa_sse)
                    if (d.opcode2 == 0xae || katmai_simd_0f(d.opcode2))
                        return pentium3_simd_cycles(d.opcode2, d.modrm, !d.ea_is_reg, d.rep == 0xf3);
                if constexpr (traits::isa_fxsr)
                    if (d.opcode2 == 0xAE)
                        return ((d.modrm >> 3) & 7) <= 1 ? 20 : 3;

            }
            if (d.opcode2 >= 0x80 && d.opcode2 <= 0x8F) return 2;
            if (d.opcode2 >= 0x90 && d.opcode2 <= 0x9F) return 1;
            if (d.opcode2 >= 0xC8 && d.opcode2 <= 0xCF) return 1;
            switch (d.opcode2) {
                case 0x00: { // SLDT/STR/LLDT/LTR/VERR/VERW
                    const u8 subop = (d.modrm >> 3) & 7;
                    return subop <= 1 ? 4 : subop <= 5 ? 20 : legacy;
                }
                case 0x01:
                    switch ((d.modrm >> 3) & 7) {
                        case 0: case 1: return 7; // SGDT/SIDT
                        case 2: case 3: return 11; // LGDT/LIDT
                        case 4: return 2; // SMSW
                        case 6: return 3; // LMSW
                        case 7: return 12; // INVLPG
                        default: return legacy; // reserved /5
                    }
                case 0x02: return 11; // LAR
                case 0x03: return 10; // LSL
                case 0x06: return 5; // CLTS
                case 0x08: case 0x09: return 4; // INVD/WBINVD
                case 0x20: case 0x21: case 0x23: return 6; // MOV from CR, from/to DR
                case 0x22: return 10; // MOV to CR
                case 0x31: return p6 ? 31 : 10; // RDTSC
                case 0xFF: return 20;
                case 0xA2: return p6 ? 36 : 15; // CPUID
                case 0xA0: case 0xA8: return 2; // PUSH FS/GS
                case 0xA1: case 0xA9: return 3; // POP FS/GS
                case 0xAF: return p6 ? 1 : 9; // IMUL
                case 0xB2: case 0xB4: case 0xB5: return 7; // LSS/LFS/LGS
                case 0xB6: case 0xB7: case 0xBE: case 0xBF:
                    return p6 ? 1 : 3;
                case 0xBC: case 0xBD: return p6 ? 1 : 6; // BSF/BSR
                case 0xB0: case 0xB1: return p6 ? 1 : 6; // CMPXCHG
                case 0xC0: case 0xC1: return p6 ? 1 : 4; // XADD
                case 0xC7: return p6 ? 2 : 10; // CMPXCHG8B m64 (grp9 /1)
                case 0xA4: case 0xA5: case 0xAC: case 0xAD: return p6 ? 1 : 3; // SHLD/SHRD
                case 0xA3: case 0xAB: case 0xB3: case 0xBB: return p6 ? 1 : 6; // BT/BTS/BTR/BTC
                case 0xBA: return p6 ? 1 : 6; // BT-group imm8 (subop 4-7)
                default: return legacy;
            }
        default:
            return legacy;
    }
}

template<variants V>
u32 core<V>::finish_fault_step() {
    clear_access_cpl();
    if (d.trap_pending) {
        // #DB is a post-instruction trap. If building its frame faults, recovery resumes from the
        // already-retired live instruction state, not from the instruction's original PC.
        d.trap_pending = false;
        start_regs.CS = regs.CS;
        start_regs.EIP = regs.EIP;
        restart_eip_only = true;
        do_interrupt(1);
    }
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        if (!cached_chain_active || native_executing) {
            end_ci_clock();
            cycles += instruction_ticks(d.cyc);
        }
    } else cycles += instruction_ticks(d.cyc);
    return take_standalone_bus_wait(instruction_ticks(d.cyc));
}

template<variants V>
u32 core<V>::settle_virtual_block_escape(u32 current_cycles,
                                         bool include_current) {
    end_ci_clock();
    if constexpr (!traits::timing_p5 && !traits::timing_p6)
        return include_current ? current_cycles : 0;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    if (include_current && !native_executing && cached_chain_active &&
        active_cached_block && executing_cell) {
        if (const auto *region = active_cached_block->region_data()) {
            const auto index = executing_cell - active_cached_block->cells.data();
            assert(index >= 0 && active_cached_block->instruction_slot(static_cast<u32>(index)));
            const u32 retired = region->sites[index].local_retired;
            assert(retired >= cached_chain_settled_cells);
            cached_chain_retired += retired - cached_chain_settled_cells;
            cached_chain_settled_cells = retired;
        }
    }
#endif
    const u32 prefix =
        native_executing
            ? native_settle_prefix + native_settle_dynamic
            : (cached_chain_active && executing_cell
                   ? cached_block_cycles_before(executing_cell)
                   : 0);
    const u32 ci_rep_dynamic = !include_current && !native_executing && d.rep && d.string_op
                                   ? instruction_ticks(d.cyc)
                                   : 0;
    if (!include_current && has_native_code_write_ci_resume()) {
        if (!native_executing) cycles += ci_rep_dynamic;
        return native_executing ? native_settle_dynamic : ci_rep_dynamic;
    }
    const u32 charge = prefix + (include_current ? current_cycles : ci_rep_dynamic);
    if (!native_executing && cached_chain_active) cycles += charge;
    return charge;
}

template<variants V>
u32 core<V>::step_unchecked() {
    return step_unchecked_impl(true);
}

template<variants V>
u32 core<V>::step_unchecked_no_interrupt() {
    return step_unchecked_impl(false);
}

template<variants V>
bool core<V>::service_pending_interrupt() {
    virtual_end() = false;
    d.cyc = 0;
    clear_access_cpl();
    d.trap_pending = false;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (irq_replay) [[unlikely]] {
        const u64 schedc = lockstep_master_cycles ? *lockstep_master_cycles :
                           rep_master_cycles ? *rep_master_cycles : cycles;
        if (irq_replay_pos >= irq_replay->size() ||
            schedc < (*irq_replay)[irq_replay_pos].cyc)
            return false;
        const irq_event ev = (*irq_replay)[irq_replay_pos++];
        if (ev.nmi) {
            pin_NMI = false;
        } else {
            const u8 local_vec = intr_ack ? intr_ack(bus_ptr) : intr_vector;
            if (local_vec != ev.vec) [[unlikely]] {
                if (!irq_replay_mismatch) {
                    irq_replay_bad_got = local_vec;
                    irq_replay_bad_expected = ev.vec;
                }
                irq_replay_mismatch++;
            }
        }
        halted = halt_wakes_at_event = false;
        wait_cycle_from = 0;
        start_regs.CS = regs.CS;
        start_regs.EIP = regs.EIP;
        restart_eip_only = true;
        do_interrupt(ev.vec);
        d.delivering = false;
        cycles += instruction_ticks(d.cyc);
        virtual_end() = true;
        return true;
    }
#endif
    if (pin_NMI) {
        pin_NMI = false;
        halted = halt_wakes_at_event = false;
        wait_cycle_from = 0;
        start_regs.CS = regs.CS;
        start_regs.EIP = regs.EIP;
        restart_eip_only = true;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (irq_record) [[unlikely]]
            irq_record->push_back({lockstep_master_cycles ? *lockstep_master_cycles :
                                   rep_master_cycles ? *rep_master_cycles : cycles, 2, true});
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (interrupt_log_file) [[unlikely]] interrupt_note(2, true);
#endif
        do_interrupt(2);
    } else if (pin_INTR && regs.F.IF && !interrupt_inhibit) {
        halted = halt_wakes_at_event = false;
        wait_cycle_from = 0;
        start_regs.CS = regs.CS;
        start_regs.EIP = regs.EIP;
        restart_eip_only = true;
        const u8 iv = intr_ack ? intr_ack(bus_ptr) : intr_vector;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (irq_record) [[unlikely]]
            irq_record->push_back({lockstep_master_cycles ? *lockstep_master_cycles :
                                   rep_master_cycles ? *rep_master_cycles : cycles, iv, false});
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (interrupt_log_file) [[unlikely]] interrupt_note(iv, false);
#endif
        do_interrupt(iv);
    } else {
        return false;
    }
    d.delivering = false;
    cycles += instruction_ticks(d.cyc);
    virtual_end() = true;
    return true;
}

template<variants V>
bool core<V>::begin_instruction(bool check_interrupts, instruction_context &context,
                                bool account_flags) {
    virtual_end() = false;
    d.cyc = 0;
    clear_access_cpl();
    d.trap_pending = false;
    if (check_interrupts && service_pending_interrupt()) return false;
    // An existing STI/MOV-SS/POP-SS shadow: the instruction about to run remains protected,
    // and can establish a fresh shadow of its own.
    context.entered_with_shadow = interrupt_inhibit;
    interrupt_inhibit = false;
    if (halted) {
        d.cyc = 2;
        cycles += instruction_ticks(d.cyc);
        virtual_end() = true;
        return false;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (account_flags && flag_profile) [[unlikely]] flag_profile->begin_instruction();
#endif

    context.start_cs = regs.CS;
    context.start_eip = regs.EIP;
    context.start_cs_base = segd[SEG_CS].base;
    context.start_cs32 = traits::isa386 && segd[SEG_CS].db;
    context.start_if = regs.F.IF;
    context.start_cr0 = regs.CR0;
    context.start_cr3 = regs.CR3;
    context.clear_rf_after = rf_pending_clear;
    rf_pending_clear = false;
    d.trap_pending = regs.F.TF;

    d.seg_override = -1;
    d.rep = 0;
    // CS.D flips the DEFAULT operand/address size; 66/67 prefixes toggle away from it
    bool cs32 = context.start_cs32;
    d.osize32 = cs32;
    d.asize32 = cs32;
    d.fetched = 0;
    d.gp_after = false;
    d.string_op = false;
    d.delivering = false;
    d.has_lock = false;
    d.abort_now = false;
    d.rep_budget_end = false;
    d.undefined_sib = false;
    d.rm_phys_size = 0;
    d.fetch_phys_valid = false;
    d.start_IP = regs.EIP;
    if constexpr (traits::isa586) {
        start_regs.CS = regs.CS;
        start_regs.EIP = regs.EIP;
        restart_eip_only = true;
    } else {
        start_regs = regs;
        restart_eip_only = false;
    }
    return true;
}

template<variants V>
__attribute__((always_inline))
void core<V>::clear_cached_instruction_transients() {
    __builtin_memset(&d.virtual_block_end, 0, sizeof(u64));
}

template<variants V>
__attribute__((always_inline))
void core<V>::load_cached_cell(decoded_cell &cell) {
    executing_cell = &cell;
    immediate_index = 0;
    d.seg_override = cell.seg_override;
    d.osize32 = cell.osize32;
    d.asize32 = cell.asize32;
    d.rep = cell.rep;
    d.has_lock = cell.has_lock;
    d.opcode = cell.opcode;
    d.opcode2 = cell.opcode2;
    d.modrm = cell.modrm;
    d.fetched = cell.length;
    d.cyc = decoded_prefix_cycles(cell);
    advance_decoded_eip(cell.length);
}

template<variants V>
void core<V>::execute_decoded_cell_once(decoded_cell &cell) {
    assert(executing_cell == &cell);
    if constexpr (traits::isa586) {
        start_regs.CS = regs.CS;
        start_regs.EIP = d.start_IP;
        restart_eip_only = true;
    }
    // POP r/m computes its EA after the stack update.
    if (cell.opcode != 0x8F) calculate_decoded_ea(cell.ea);
    static constexpr auto bodies = []<size_t... I>(std::index_sequence<I...>) {
        return std::array<insfunc, sizeof...(I)>{
            &core::template ins_cached_generic<primary_opcode_handler(I)>...};
    }(std::make_index_sequence<256>{});
    const bool raw = cached_chain_host_mmu;
    if (cell.prefix_cycles & decoded_cell_checked_memory)
        cached_chain_host_mmu = false;
    bodies[cell.opcode](this);
    cached_chain_host_mmu = raw;
    if (cell.opcode == 0x9D || cell.opcode == 0xCF)
        request_pending_interrupt_boundary();
}

template<variants V>
void core<V>::run(u64 *master_cycles, const i64 *next_event,
                                      u64 fallback_deadline) {
    wait_parked = 0;
    wait_cycle_from = 0;
    const bool resume = has_native_code_write_ci_resume();
    begin_scheduler_slice(master_cycles, next_event, fallback_deadline);
    if (!resume) {
        if (*master_cycles >= cached_chain_deadline) {
            end_scheduler_slice();
            return;
        }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (trace_hash_file) [[unlikely]]
            trace_note(*master_cycles, next_event ? *next_event : -1, fallback_deadline);
#endif
        clear_access_cpl();
        clear_cached_instruction_transients();
        d.cyc = d.fetched = d.rep = 0;
        d.fetch_phys_valid = false;
        d.start_IP = regs.EIP;
        start_regs.CS = regs.CS;
        start_regs.EIP = regs.EIP;
        restart_eip_only = true;
        if (service_pending_interrupt()) {
            *master_cycles += instruction_ticks(d.cyc);
            end_scheduler_slice();
            return;
        }
        if (halted) {
            idle_until(master_cycles, cached_chain_deadline);
            if (halt_wakes_at_event) halted = halt_wakes_at_event = false;
            end_scheduler_slice();
            return;
        }
        if (!virtual_block_active) begin_virtual_block();
        if (!active_cached_block && !pending_decode_block) {
            const u32 offset = traits::isa386 && segd[SEG_CS].db ? regs.EIP : regs.IP;
            span_chk(SEG_CS, offset, 1);
            (void)xlate(phys(SEG_CS, offset), false);
            begin_cached_block();
        }
        compile_pending_cached_block();
    }
    if (!active_cached_block) {
        fprintf(stderr, "[x86] fatal: run lost its decoded CI owner at %04x:%08x\n",
                regs.CS, regs.EIP);
        abort();
    }
    const bool lost_owner = run_cached_chain(*active_cached_block, master_cycles,
                                             next_event, fallback_deadline);
    if (lost_owner) {
        fprintf(stderr, "[x86] fatal: normal run requested interpreter fallback\n");
        abort();
    }
    end_virtual_block();
    service_requested_reset();
}

template<variants V>
u32 core<V>::debugger_step_unchecked(u64 *scheduler_cycles) {
    end_virtual_block();
    if (scheduler_cycles) begin_scheduler_slice(scheduler_cycles, nullptr, UINT64_MAX);
    const u32 consumed = step_unchecked_impl(true, true);
    end_scheduler_slice();
    return consumed;
}

template<variants V>
u32 core<V>::run_virtual_block(u64 *master_cycles, const i64 *next_event,
                                                    u64 fallback_deadline,
                                                    u32 max_instructions) {
    wait_parked = 0;
    wait_cycle_from = 0;
    const bool code_write_resume = native_code_write_ci_resume_pending;
    const bool memory_reflect_resume = native_memory_reflect_ci_resume_pending;
    const bool fault_resume = code_write_resume || memory_reflect_resume;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (trace_hash_file && !fault_resume) [[unlikely]]
        trace_note(*master_cycles, next_event ? *next_event : -1, fallback_deadline);
#endif
    begin_scheduler_slice(master_cycles, next_event, fallback_deadline);
    u32 retired = 0;
    bool entry_interrupts_checked = false;
    bool first_decode_chain = cached_decode_cycle_limit != 0;
#if defined(EMUSYNE_X64_PARA)
    bool cold_para_owner = false;
    first_decode_chain |= native_state && native_para_first_execution;
#endif
    if (first_decode_chain && cached_chain_enabled && pending_decode_block &&
        !fault_resume && !halted && !interrupt_inhibit && !regs.F.TF &&
        max_instructions > 1) {
        clear_access_cpl();
        clear_cached_instruction_transients();
        d.cyc = 0;
        d.fetched = 0;
        d.rep = 0;
        d.fetch_phys_valid = false;
        d.start_IP = regs.EIP;
        start_regs.CS = regs.CS;
        start_regs.EIP = regs.EIP;
        restart_eip_only = true;
        if (service_pending_interrupt()) {
            *master_cycles += instruction_ticks(d.cyc);
            end_scheduler_slice();
            if (service_requested_reset()) virtual_end() = true;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            return 1;
#else
            return 0;
#endif
        }
        compile_pending_cached_block();
#if defined(EMUSYNE_X64_PARA)
        cold_para_owner = native_state && native_para_first_execution &&
            !cached_decode_cycle_limit && active_cached_block && !active_cached_block->region_data();
#endif
        entry_interrupts_checked = true;
    }
    if ((cached_chain_enabled || fault_resume) && active_cached_block &&
        (fault_resume ||
         (!interrupt_inhibit && !regs.F.TF &&
          active_cached_block->instruction_count <= max_instructions))) {
        if (!fault_resume && !entry_interrupts_checked) {
            instruction_context context{};
            if (!begin_instruction(true, context, false)) {
                *master_cycles += instruction_ticks(d.cyc ? d.cyc : 1);
                end_scheduler_slice();
                if (service_requested_reset()) virtual_end() = true;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                return 1;
#else
                return 0;
#endif
            }
            rf_pending_clear = context.clear_rf_after;
        }
#if defined(EMUSYNE_X64_PARA)
        if (cold_para_owner) {
            const u64 cost = std::max<u64>(1, active_cached_block->cells.back().immediate0);
            native_start_deadline_limit = UINT64_MAX - *master_cycles < cost
                ? UINT64_MAX : *master_cycles + cost;
            refresh_scheduler_deadline();
        }
#endif
        const bool lost_ci_owner = run_cached_chain(*active_cached_block, master_cycles, next_event,
                                                    fallback_deadline);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        retired = cached_chain_retired;
#endif
        if (guest_reset_pending) {
            end_scheduler_slice();
            service_requested_reset();
            virtual_end() = true;
            return retired;
        }
        if (lost_ci_owner) {
            fprintf(stderr, "[x86] fatal: cached chain requested ordinary-interpreter fallback\n");
            abort();
        }
        end_scheduler_slice();
        return retired;
    }

    while (retired < max_instructions) {
        const u32 consumed = retired ? step_unchecked_no_interrupt() : step_unchecked();
        if constexpr (traits::timing_p5 || traits::timing_p6) *master_cycles += consumed;
        else *master_cycles += consumed ? consumed : 1;
        retired++;
        if (virtual_end()) break;
    }
    end_scheduler_slice();
    if (service_requested_reset())
        virtual_end() = true;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    return retired;
#else
    return 0;
#endif
}

template<variants V>
u32 core<V>::step_unchecked_impl(bool check_interrupts, bool force_generic) {
    instruction_context context{};
    if (!begin_instruction(check_interrupts, context)) return instruction_ticks(d.cyc);
    const bool had_pending_block = pending_decode_block != nullptr;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (!(native_lockstep && native_lockstep->replaying))
#endif
        compile_pending_cached_block();
    decoded_cell *cell = force_generic ? nullptr : cached_cell();
    if (cell) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] ci_profile->step_cached_cells++;
#endif

        if (cell->exec == &core::cached_deferred_fetch) [[unlikely]]
            materialize_deferred_fetch(*cell);
        load_cached_cell(*cell);
        execute_decoded_cell_once(*cell);
        executing_cell = nullptr;
    } else {
        if constexpr (traits::timing_p5 || traits::timing_p6) {
            if (virtual_block_active && !force_generic) {
                const bool cs32 = traits::isa386 && segd[SEG_CS].db;
                const u32 offset = cs32 ? regs.EIP : regs.IP;
                span_chk(SEG_CS, offset, 1);
                const u32 linear = phys(SEG_CS, offset);
                (void)xlate(linear, false);
                fprintf(stderr,
                        "[x86] fatal: CI owner construction failed at CS:EIP=%04x:%08x\n",
                        regs.CS, regs.EIP);
                abort();
            }
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] {
            ci_profile->step_ordinary_decode++;
            if (force_generic) ci_profile->step_forced_generic++;
        }
#endif

        for (;;) {
            u8 op = fetch8();
            if (op == 0x26) { d.seg_override = 0; d.cyc += 2; continue; }
            if (op == 0x2E) { d.seg_override = 1; d.cyc += 2; continue; }
            if (op == 0x36) { d.seg_override = 2; d.cyc += 2; continue; }
            if (op == 0x3E) { d.seg_override = 3; d.cyc += 2; continue; }
            // LOCK; F1 is a LOCK alias before the 386 and INT1 (ICEBP) from the 386 on.
            if (op == 0xF0 || (op == 0xF1 && !traits::isa386)) { d.has_lock = true; d.cyc += 2; continue; }
            if (traits::isa386) {
                if (op == 0x66) { d.osize32 = !context.start_cs32; d.cyc += 2; continue; }
                if (op == 0x67) { d.asize32 = !context.start_cs32; d.cyc += 2; continue; }
                if (op == 0x64) { d.seg_override = 4; d.cyc += 2; continue; }
                if (op == 0x65) { d.seg_override = 5; d.cyc += 2; continue; }
            }
            if (op == 0xF2 || op == 0xF3) { d.rep = op; d.cyc += 2; continue; }
            d.opcode = op;
            break;
        }
        if (d.has_lock && traits::isa386 && d.opcode != 0x0F && !takes_modrm[d.opcode]) fault(6); // lock on no-modrm op
        opcode_table[d.opcode](this);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (ci_profile) [[unlikely]] {
            ci_profile->ordinary_opcode[d.opcode]++;
            if (d.opcode == 0x0F) ci_profile->ordinary_opcode0f[d.opcode2]++;
            if (had_pending_block) {
                ci_profile->failed_start_opcode[d.opcode]++;
                if (d.opcode == 0x0F) ci_profile->failed_start_opcode0f[d.opcode2]++;
            }
        }
#endif

    }
    return finish_instruction(context, cell);
}

template<variants V>
u32 core<V>::finish_instruction(const instruction_context &context, decoded_cell *cell) {
    bool delivered_post_instruction_fault = false;
    if (guest_reset_pending) d.trap_pending = false;
    if (!guest_reset_pending && d.gp_after) {
        regs.IP = d.start_IP;
        d.trap_pending = false; // a fault suppresses the instruction's pending single-step trap
        do_interrupt(13, traits::isa386 && (regs.CR0 & 1) ? 0 : -1, false, true);
        d.delivering = false;
        delivered_post_instruction_fault = true;
    }
    // 386 fetch unit does not wrap at 64K: an instruction ending exactly at the CS limit
    // commits, then the sequential fetch past it faults #GP, pushed IP = wrapped 0.
    else if (!guest_reset_pending && traits::isa386 && !halted && regs.CS == start_regs.CS &&
             d.start_IP + d.fetched > segd[SEG_CS].limit &&
             regs.EIP == ((d.start_IP + d.fetched) & 0xFFFF)) {
        d.trap_pending = false;
        do_interrupt(13, 0, false, true);
        d.delivering = false;
        delivered_post_instruction_fault = true;
    }

    if (context.clear_rf_after && !rf_pending_clear) {
        regs.F.RF = 0;
        native_mask_refresh();
    }
    if (!d.gp_after && !(d.rep && d.string_op)) {
        if constexpr (traits::timing_p5 || traits::timing_p6) {
            if (cell) d.cyc = cell->modeled_cycles / instruction_tick_scale;
            else d.cyc = modeled_instruction_cycles(d.cyc);
        }
    }
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
    note_ci_profile_retire(cell ? cell->opcode : d.opcode,
                           cell ? cell->opcode2 : d.opcode2);
#endif

    u32 consumed = finish_fault_step();
    if (cell) {
        cached_cell_index++;
        cached_cell_offset += cell->length;
    }

    if (cached_chain_active) {
        virtual_end() = virtual_end() || delivered_post_instruction_fault || d.rep_budget_end;
        return consumed;
    }

    if (native_code_write_ci_resume_exit_after_retry) [[unlikely]] {
        native_code_write_ci_resume_exit_after_retry = false;
        virtual_end() = true;
    }

    const u32 sequential_eip = context.start_cs32
                                   ? context.start_eip + d.fetched
                                   : (context.start_eip + d.fetched) & 0xFFFFu;
    const u32 final_linear = segd[SEG_CS].base + regs.EIP;
    decoded_cell_build decoded{};
    decoded.opcode = d.opcode;
    decoded.opcode2 = d.opcode2;
    decoded.subop = (d.modrm >> 3) & 7;
    bool decoded_boundary = decoded_cell_ends_block(decoded);
    if (cell && active_cached_block &&
        cached_cell_index >= active_cached_block->instruction_count)
        decoded_boundary = true;
    const bool decoded_owner_cell = cell && active_cached_block;
    virtual_end() =
        virtual_end() || delivered_post_instruction_fault ||
        d.rep_budget_end ||
        (!decoded_owner_cell &&
         (context.entered_with_shadow || interrupt_inhibit)) ||
        halted ||
        regs.CS != context.start_cs || regs.EIP != sequential_eip ||
        segd[SEG_CS].base != context.start_cs_base ||
        segd[SEG_CS].db != context.start_cs32 ||
        regs.CR0 != context.start_cr0 || regs.CR3 != context.start_cr3 ||
        (!decoded_owner_cell &&
         ((context.start_cs_base + context.start_eip) >> 12) != (final_linear >> 12)) ||
        decoded_boundary;

    const bool irq_window_opened =
        (!context.start_if && regs.F.IF && !interrupt_inhibit) ||
        (context.entered_with_shadow && regs.F.IF && !interrupt_inhibit);
    if (virtual_block_active && irq_window_opened && pin_INTR) [[unlikely]] {
        virtual_end() = true;
        request_pending_interrupt_boundary();
    }
    return consumed;
}

template<variants V>
__attribute__((noinline)) u32 core<V>::finish_cached_instruction(bool clear_rf_after,
                                                                  decoded_cell *cell,
                                                                  bool already_profiled) {
    bool delivered_post_instruction_fault = false;
    if (guest_reset_pending) d.trap_pending = false;
    if (!guest_reset_pending && d.gp_after) {
        regs.IP = d.start_IP;
        d.trap_pending = false;
        do_interrupt(13, traits::isa386 && (regs.CR0 & 1) ? 0 : -1, false, true);
        d.delivering = false;
        delivered_post_instruction_fault = true;
    } else if (!guest_reset_pending && traits::isa386 && !halted && regs.CS == start_regs.CS &&
               d.start_IP + d.fetched > segd[SEG_CS].limit &&
               regs.EIP == ((d.start_IP + d.fetched) & 0xFFFF)) {
        d.trap_pending = false;
        do_interrupt(13, 0, false, true);
        d.delivering = false;
        delivered_post_instruction_fault = true;
    }

    if (clear_rf_after && !rf_pending_clear) {
        regs.F.RF = 0;
        native_mask_refresh();
    }
    if (!d.gp_after && !(d.rep && d.string_op)) {
        if constexpr (traits::timing_p5 || traits::timing_p6) d.cyc = cell->modeled_cycles / instruction_tick_scale;
    }
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
    if (!already_profiled) note_ci_profile_retire(cell->opcode, cell->opcode2);
#endif

    const u32 consumed = finish_fault_step();
    cached_cell_index++;
    cached_cell_offset += cell->length;
    virtual_end() = virtual_end() || delivered_post_instruction_fault || d.rep_budget_end;
    return consumed;
}


#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#include "diagnostics/ci_watch.inc"
#include "diagnostics/memory_watch.inc"
#endif

#include "ci/opcodes.inc"

#include "ci/execute.inc"

template<variants V>
void core<V>::build_opcode_table() {
    for (u32 op = 0; op < 256; op++)
        takes_modrm[op] = opcode_takes_modrm(op);
    for (u32 op = 0; op < 256; ++op)
        opcode_table[op] = primary_opcode_handler(op);
}

} // namespace X86
