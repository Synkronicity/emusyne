#pragma once
#include "../../x86.h"
#include "../../x86_native_validator.h"

namespace X86 {

// Win64 C convention: calls reserve 32 bytes of shadow space and keep RSI/RDI and XMM6-15 live
// across the call. Win64 needs no attribute; it is the default.
#if defined(EMUSYNE_X64_PARA) && !defined(_WIN32)
#  define X86_PARA_C_ABI __attribute__((ms_abi))
#else
#  define X86_PARA_C_ABI
#endif
template<typename R, typename... A>
inline const void *para_c_entry(R(X86_PARA_C_ABI *f)(A...)) { return reinterpret_cast<const void *>(f); }

#if defined(__aarch64__)
#  define X86_JIT_HR_CPU "r19"
#  if defined(PC_CI_NATIVE_GPR_PIN)
#    define X86_JIT_HR_RET "r15"
#    define X86_JIT_HR_PC "r20"
#  else
#    define X86_JIT_HR_RET "r20"
#  endif
#  if defined(PC_CI_NATIVE_GPR_PIN)
#    define X86_JIT_GPR_PIN 1
#    define X86_JIT_HR_NEXT "r15"
#    define X86_JIT_REGPIN_COUNT 8
#    if defined(PC_CI_NATIVE_GPR_PIN_CALLER)
#      define X86_JIT_GPR_PIN_CALLER 1
#      if PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 8
#      define X86_JIT_HR_G0 "r0"
#      define X86_JIT_HR_G1 "r1"
#      define X86_JIT_HR_G2 "r2"
#      define X86_JIT_HR_G3 "r3"
#      define X86_JIT_HR_G4 "r4"
#      define X86_JIT_HR_G5 "r5"
#      define X86_JIT_HR_G6 "r7"
#      define X86_JIT_HR_G7 "r17"
#      define X86_JIT_HR_FLAG5 "r21"
#      elif PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 7
#      define X86_JIT_HR_G0 "r0"
#      define X86_JIT_HR_G1 "r1"
#      define X86_JIT_HR_G2 "r2"
#      define X86_JIT_HR_G3 "r3"
#      define X86_JIT_HR_G4 "r4"
#      define X86_JIT_HR_G5 "r5"
#      define X86_JIT_HR_G6 "r7"
#      define X86_JIT_HR_G7 "r21"
#      define X86_JIT_HR_FLAG5 "r17"
#      elif PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 4
#      define X86_JIT_HR_G0 "r0"
#      define X86_JIT_HR_G1 "r1"
#      define X86_JIT_HR_G2 "r2"
#      define X86_JIT_HR_G3 "r3"
#      define X86_JIT_HR_G4 "r25"
#      define X86_JIT_HR_G5 "r26"
#      define X86_JIT_HR_G6 "r27"
#      define X86_JIT_HR_G7 "r28"
#      define X86_JIT_HR_FLAG5 "r17"
#      else
#      error "Unsupported PC_CI_NATIVE_GPR_PIN_CALLER_COUNT"
#      endif
#    else
#    define X86_JIT_HR_G0 "r21"
#    define X86_JIT_HR_G1 "r22"
#    define X86_JIT_HR_G2 "r23"
#    define X86_JIT_HR_G3 "r24"
#    define X86_JIT_HR_G4 "r25"
#    define X86_JIT_HR_G5 "r26"
#    define X86_JIT_HR_G6 "r27"
#    define X86_JIT_HR_G7 "r28"
#    endif
#  else
#    define X86_JIT_HR_NEXT "r21"
#    define X86_JIT_HR_MASK "r22"
#  endif
#    define X86_JIT_SHARED_BOUNDARY 1
#    if !X86_JIT_GPR_PIN
#      define X86_JIT_HR_SOURCE "r23"
#      define X86_JIT_HR_ENTRY "r24"
#      define X86_JIT_REGPIN_COUNT 1
#      define X86_JIT_HR_G0 "r25"
#    elif X86_JIT_GPR_PIN_CALLER
#      define X86_JIT_HR_MASK "r22"
#      define X86_JIT_HR_SOURCE "r23"
#      define X86_JIT_HR_ENTRY "r24"
#      if PC_CI_NATIVE_GPR_PIN_CALLER_COUNT == 4
#        define X86_JIT_HR_BUDGET "r21"
#      else
#        define X86_JIT_HR_BUDGET "r26"
#      endif
#    endif
#  define X86_JIT_HAVE_NATIVE 1
#elif defined(EMUSYNE_X64_PARA) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#  define X86_JIT_X64_PIN 1
#  define X86_JIT_SHARED_BOUNDARY 1
#  define X86_JIT_GPR_PIN 1
#  define X86_JIT_GPR_PIN_CALLER 1
#  define X86_JIT_REGPIN_COUNT 8
#  define X86_JIT_HR_CPU "r15"
#  define X86_JIT_HR_ENTRY "r14"
#  define X86_JIT_HR_BUDGET "r13"
#  define X86_JIT_HR_G0 "rax"
#  define X86_JIT_HR_G1 "rcx"
#  define X86_JIT_HR_G2 "rdx"
#  define X86_JIT_HR_G3 "rbx"
#  define X86_JIT_HR_G4 "r12"
#  define X86_JIT_HR_G5 "rbp"
#  define X86_JIT_HR_G6 "rsi"
#  define X86_JIT_HR_G7 "rdi"
#  define X86_JIT_HR_FLAG5 "r8"
#  define X86_JIT_HAVE_NATIVE 1
#elif defined(__x86_64__)
#  if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#    define X86_JIT_SHARED_BOUNDARY 1
#    define X86_JIT_HR_SOURCE "rsi"
#    define X86_JIT_HR_ENTRY "rdi"
#  else
#    define X86_JIT_SHARED_BOUNDARY 0
#  endif
#  define X86_JIT_HR_CPU "rbx"
#  define X86_JIT_HR_RET "r12"
#  define X86_JIT_HR_NEXT "r13"
#  define X86_JIT_HR_MASK "r14"
#  define X86_JIT_HR_BUDGET "r15"
#  define X86_JIT_HAVE_NATIVE 1
#else
#  define X86_JIT_SHARED_BOUNDARY 0
#  define X86_JIT_HAVE_NATIVE 0
#endif

#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW) && \
    !X86_JIT_SHARED_BOUNDARY
#  error "HOT/SLOW shared-P dispatch requires a shared driver"
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW) && X86_JIT_GPR_PIN && \
    !X86_JIT_GPR_PIN_CALLER
#  error "HOT/SLOW shared-P dispatch requires the fixed shared-boundary entry carrier"
#endif

#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW) && X86_JIT_SHARED_BOUNDARY && \
    ((defined(__aarch64__) && X86_JIT_GPR_PIN_CALLER) || \
     defined(EMUSYNE_X64_PARA))
#  define X86_JIT_SOURCE_BOUNDARY 1
#else
#  define X86_JIT_SOURCE_BOUNDARY 0
#endif

#ifndef X86_JIT_X64_PIN
#  define X86_JIT_X64_PIN 0
#endif

#ifndef X86_JIT_REGPIN_COUNT
#  define X86_JIT_REGPIN_COUNT 0
#endif
#ifndef X86_JIT_GPR_PIN
#  define X86_JIT_GPR_PIN 0
#endif
#ifndef X86_JIT_GPR_PIN_CALLER
#  define X86_JIT_GPR_PIN_CALLER 0
#endif
#if defined(__aarch64__) && X86_JIT_GPR_PIN && X86_JIT_SHARED_BOUNDARY
#  define X86_JIT_PC_RESIDENT 1
#else
#  define X86_JIT_PC_RESIDENT 0
#endif
#if X86_FLAGS_NZCV
#  define X86_JIT_FLAG_NZCV 1
#else
#  define X86_JIT_FLAG_NZCV 0
#endif
#if X86_JIT_FLAG_NZCV
#  define X86_JIT_NZCV_AUX_RESIDENT 1
#else
#  define X86_JIT_NZCV_AUX_RESIDENT 0
#endif
#if X86_JIT_FLAG_NZCV
#  define X86_JIT_NZCV_CFG 1
#else
#  define X86_JIT_NZCV_CFG 0
#endif
using x86_native_fn = void (*)(void *cpu, void *entry);

#if defined(EMUSYNE_X64_PARA)
__attribute__((always_inline)) static inline void
x86_jit_enter(x86_native_fn fn, void *cpu, void *entry, bool host_x87,
              void *host_x87_guest, void *host_x87_ambient) {
#else
__attribute__((always_inline)) static inline void
x86_jit_enter(x86_native_fn fn, void *cpu, void *entry) {
#endif
#if defined(__aarch64__)
    register u64 a0 asm("x0") = reinterpret_cast<u64>(cpu);
    register u64 a1 asm("x1") = reinterpret_cast<u64>(entry);
    register x86_native_fn fr asm("x16") = fn;
    asm volatile(
        "stp q8, q9, [sp, #-128]!\n\t"
        "stp q10, q11, [sp, #32]\n\t"
        "stp q12, q13, [sp, #64]\n\t"
        "stp q14, q15, [sp, #96]\n\t"
        "stp x19, x20, [sp, #-80]!\n\t"
        "stp x21, x22, [sp, #16]\n\t"
        "stp x23, x24, [sp, #32]\n\t"
        "stp x25, x26, [sp, #48]\n\t"
        "stp x27, x28, [sp, #64]\n\t"
        "blr %[fn]\n\t"
        "ldp x27, x28, [sp, #64]\n\t"
        "ldp x25, x26, [sp, #48]\n\t"
        "ldp x23, x24, [sp, #32]\n\t"
        "ldp x21, x22, [sp, #16]\n\t"
        "ldp x19, x20, [sp], #80\n\t"
        "ldp q14, q15, [sp, #96]\n\t"
        "ldp q12, q13, [sp, #64]\n\t"
        "ldp q10, q11, [sp, #32]\n\t"
        "ldp q8, q9, [sp], #128"
        : "+r"(a0), "+r"(a1), [fn] "+r"(fr)
        :
        :
          "x2",
          // x16/x17 are IP0/IP1: veneers use them freely
          "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
          "x14", "x15",
          "x17",
          "x30", "cc", "memory",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
#elif defined(__x86_64__) && defined(_WIN32)
    register u64 a0 asm("rcx") = reinterpret_cast<u64>(cpu);
    register u64 a1 asm("rdx") = reinterpret_cast<u64>(entry);
    register x86_native_fn fr asm("r10") = fn;
#if defined(__clang__)
    register u64 hx asm("r8") = host_x87;
    register void *hg asm("r9") = host_x87_guest;
    register void *ha asm("r11") = host_x87_ambient;
#endif
    asm volatile(
        "push %%rbp\n\t"
        "push %%rbx\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "push %%r14\n\t"
        "push %%r15\n\t"
        "push %%rsi\n\t"
        "push %%rdi\n\t"
#if defined(__clang__)
        // 0..31 are Win64 shadow space.
        "sub $64, %%rsp\n\t"
        "mov %[guest], 32(%%rsp)\n\t"
        "mov %[ambient], 40(%%rsp)\n\t"
        "mov %[host_x87], 48(%%rsp)\n\t"
        "test %[host_x87], %[host_x87]\n\t"
        "jz 0f\n\t"
        "fxsave64 (%[ambient])\n\t"
        "0:\n\t"
        "call *%[fn]\n\t"
        "mov 48(%%rsp), %%r11\n\t"
        "test %%r11, %%r11\n\t"
        "jz 1f\n\t"
        "mov 40(%%rsp), %%r9\n\t"
        "fxrstor64 (%%r9)\n\t"
        "1:\n\t"
        "add $64, %%rsp\n\t"
#else
        "sub $32, %%rsp\n\t"
        "call *%[fn]\n\t"
        "add $32, %%rsp\n\t"
#endif
        "pop %%rdi\n\t"
        "pop %%rsi\n\t"
        "pop %%r15\n\t"
        "pop %%r14\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%rbx\n\t"
        "pop %%rbp"
        : "+r"(a0), "+r"(a1), [fn] "+r"(fr)
#if defined(__clang__)
          ,
          [host_x87] "+r"(hx), [guest] "+r"(hg), [ambient] "+r"(ha)
#endif
        :
        : "rax", "cc", "memory",
#if !defined(__clang__)
          "r8", "r9", "r11",
#endif
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5"
#if X86_JIT_X64_PIN
          , "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
          "xmm12", "xmm13", "xmm14", "xmm15"
#endif
          );
#elif defined(EMUSYNE_X64_PARA)
    // SysV: every XMM and RSI/RDI are caller-saved, and nothing reserves shadow space.
    // The 128-byte red zone below RSP may hold the caller's locals.
    register u64 a0 asm("rdi") = reinterpret_cast<u64>(cpu);
    register u64 a1 asm("rsi") = reinterpret_cast<u64>(entry);
    register x86_native_fn fr asm("r10") = fn;
    register u64 hx asm("r8") = host_x87;
    register void *hg asm("r9") = host_x87_guest;
    register void *ha asm("r11") = host_x87_ambient;
    asm volatile(
        "lea -128(%%rsp), %%rsp\n\t"
        "mov %%rsp, %%rax\n\t"
        "and $-16, %%rsp\n\t"
        "push %%rax\n\t"
        "push %%rbp\n\t"
        "push %%rbx\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "push %%r14\n\t"
        "push %%r15\n\t"
        "sub $40, %%rsp\n\t"
        "mov %[guest], 0(%%rsp)\n\t"
        "mov %[ambient], 8(%%rsp)\n\t"
        "mov %[host_x87], 16(%%rsp)\n\t"
        "test %[host_x87], %[host_x87]\n\t"
        "jz 0f\n\t"
        "fxsave64 (%[ambient])\n\t"
        "0:\n\t"
        "call *%[fn]\n\t"
        "mov 16(%%rsp), %%r11\n\t"
        "test %%r11, %%r11\n\t"
        "jz 1f\n\t"
        "mov 8(%%rsp), %%r9\n\t"
        "fxrstor64 (%%r9)\n\t"
        "1:\n\t"
        "add $40, %%rsp\n\t"
        "pop %%r15\n\t"
        "pop %%r14\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%rbx\n\t"
        "pop %%rbp\n\t"
        "pop %%rsp\n\t"
        "lea 128(%%rsp), %%rsp"
        : "+r"(a0), "+r"(a1), [fn] "+r"(fr),
          [host_x87] "+r"(hx), [guest] "+r"(hg), [ambient] "+r"(ha)
        :
        : "rax", "rcx", "rdx", "cc", "memory",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#elif defined(__x86_64__)
    register u64 a0 asm("rdi") = reinterpret_cast<u64>(cpu);
    register u64 a1 asm("rsi") = reinterpret_cast<u64>(entry);
    register x86_native_fn fr asm("r10") = fn;
    asm volatile(
        "push %%rbx\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "push %%r14\n\t"
        "push %%r15\n\t"
        "sub $8, %%rsp\n\t"
        "call *%[fn]\n\t"
        "add $8, %%rsp\n\t"
        "pop %%r15\n\t"
        "pop %%r14\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%rbx"
        : "+r"(a0), "+r"(a1), [fn] "+r"(fr)
        :
        : "rax", "rcx", "rdx", "r8", "r9", "r11", "cc", "memory",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#else
    fn(cpu, entry);
#endif
}

struct x86_mir_layout {
    i64 reg[8]{};
    i64 eip{};
    i64 f_cf{}, f_pf{}, f_af{}, f_zf{}, f_sf{}, f_of{}, f_tf{}, f_if{}, f_df{};
    i64 f_iopl{}, f_nt{}, f_ac{}, f_id{};
    i64 interrupt_inhibit{}, pin_nmi{}, pin_intr{}, halted{};
    i64 f_nzcv{}, f_pa{};
    i64 cr0{}, cr4{}, xmm{}, mxcsr{};
    i64 gdtr_base{}, gdtr_limit{}, ldtr_base{}, ldtr_limit{};
    i64 idtr_base{}, idtr_limit{}, ldtr_sel{}, tr_sel{};
    i64 cr2{};
    i64 port_value{};
    i64 rep_yield{};
    i64 dr[8]{}; // DR0-DR7; DR4/DR5 alias DR6/DR7
    i64 stack_cache_page{};
    i64 fast_ram{}, fast_ram_limit{};
    i64 code_spans{};
    i64 code_byte_index{};
    i64 code_byte_maps{};
    i64 segd{};
    i64 segd_stride{};
    i64 sg_base{}, sg_limit{}, sg_db{}, sg_wr{}, sg_ed{}, sg_flat{}, sg_flatw{};
    i64 sg_valid{}, sg_pl{};
    i64 cycles{};
    i64 apic_base{};
    i64 tsc_offset{};
    i64 dynamic_tsc_counter_start{}, dynamic_tsc_base{}, dynamic_tsc_per_tick{};
    i64 wait_loop_cycles{};
    i64 wait_parked{};
    i64 wait_cycle_from{};
    i64 wait_cycle_budget{};
    i64 wait_idle_ticks{}, wait_idles{};
    i64 timestamp_rate_denominator{}, timestamp_epoch_cycles{}, timestamp_epoch_value{};
    i64 ccmc{};
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    i64 ccret{};
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    i64 lockstep_retired_hint{};
    i64 lockstep_retired_base{};
    i64 lockstep_single_artifact{};
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    i64 frame_native_blocks{}, frame_native_cells{};
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    i64 frame_native_x87{};
#endif
#if defined(PC_CODE_WRITE_PROFILE)
    i64 cwp_touches{}, cwp_bytes{}, cwp_unique{}, cwp_span{}, cwp_offspan{}, cwp_bumps{};
    i64 cwp_unique_bumped{};
    i64 cwp_epoch{};
#endif
    i64 rstack{}, rsp{}, rfill_rec{}, rfill_eip{};
    i64 lcache{}, slcache{}, fetchagen{}, cr3{};
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
    i64 host_dispatch_aperture{}, host_dispatch_fallback{};
#if defined(X86_SLOW_PROFILE)
    i64 slow_counts{};
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
    i64 host_dispatch_resolver{};
    i64 host_dispatch_user_key_valid{};
    i64 dynamic_break_pending{};
    i64 host_dispatch_dynamic_boundary{};
    i64 host_dispatch_forced_boundary{};
    i64 host_dispatch_owner_handoff{};
    i64 host_dispatch_guard_handoff{};
    i64 host_dispatch_validation_handoff{};
    i64 host_dispatch_validation_many_handoff{};
    i64 host_dispatch_validation_region_handoff{};
    native_validator_layout validator;
    i64 validation_load_pc{}, validation_fault_handoff{};
#endif
#endif
    i64 hread{};
    i64 hwrite{};
    i64 hpara{};
    i64 hflags{}, hperm{}, hphys{}, code_state{}, htable_refs{}, hfetch_a{};
    i64 ci_raw_access{};
    i64 hypercall_acceleration{};
#if X86_JIT_GPR_PIN
    i64 boundary_source{}, boundary_entry{};
    i64 gpr_pins_live{};
#endif
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
    i64 fault_cycle_base{};
#endif
    i64 nsm{};
    i64 ccne{}, ccfb{};
    i64 ccdl{};
    i64 clock_bias{};
    i64 para_request{};
    i64 device_value{};
    i64 getter_linear{}, getter_zero{}, getter_nonzero{}, getter_word{}, guest_ts{};
    i64 c_mxcsr{};
    i64 string_count_upper{};
    i64 link_mode_key{};
    i64 cs{}, srcs{};
    i64 reo{}, vbe{};
    i64 d_acpl{};
#if defined(PC_CHURN_CENSUS)
    i64 churn_seam_entry{}, churn_seam_release{}, churn_seam_kind{};
#endif
    i64 cbse{};
    i64 d_reset{};
    i64 d_cyc{}, d_asize32{}, d_start_ip{};
    i64 sr_eip{}, sr_cs{};
    i64 restart_eip_only{};
    i64 settle_prefix{};
    i64 settle_dynamic{};
    i64 fsw{}, fcw{}, ftop{}, ftag{};
    i64 fhost_rounding_applied{};
    i64 fhost_control_valid{};
    i64 fhost_control_pending{};
    i64 fmmx{}, fmmx_raw_mask{};
    i64 fst_raw{}, fnative_precision{};
    i64 fwide{};
    i64 fst_d{}, fst_f{};
#if defined(EMUSYNE_X64_PARA)
    i64 host_x87_guest{}, host_x87_ambient{}, host_x87_enabled{}, host_x87_dirty{};
#endif
    i64 rmw_direct_host{};
    i64 fopc{}, fins_sel{}, fins_off{}, fdata_sel{}, fdata_off{};
    i64 f_vm{};
    i64 ftop_adj{};
    i64 nbp{};
    i64 nbci{};
    i64 burst_exit_reason{}, burst_exit_eip{};
    i64 nbci_cell{};
    i64 dispatch_validation_owner{};
    i64 settled_cycles{};
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    i64 settled_cells{};
#endif
    i64 bail1{};
    i64 sse_cold_exit{};
    i64 checked_source_start[2]{}, checked_source_end[2]{};
    i64 checked_self_invalidated{};
    i64 segsel[6]{};
    i64 te_tag{}, te_user_tag{}, te_phys{}, te_host{}, te_perm{}, te_stride{};
    i64 native_pointer{};
    i64 rf_pending{}; // RF survives an IRET into the next instruction
    i64 f_rf{};
};

enum : u64 {
    XNF_MOV = 1ull << 0, // 88-8B, B0-BF, C6/C7, A0-A3
    XNF_MOVX = 1ull << 1, // 0F B6/B7/BE/BF
    XNF_LEA = 1ull << 2, // 8D
    XNF_ALU = 1ull << 3, // 00-3D rows, 80/81/83, TEST 84/85/A8/A9/F6-F7(0,1)
    XNF_INCDEC = 1ull << 4, // 40-4F, FE/FF(0,1), NOT/NEG F6-F7(2,3)
    XNF_STACK = 1ull << 5, // segment PUSH, 50-5F, 68/6A, FF(6)
    XNF_SHIFT = 1ull << 6, // C0/C1, D0-D3
    XNF_JCC = 1ull << 7, // 70-7F, 0F 80-8F, E9/EB
    XNF_CALLRET = 1ull << 8, // E8, C2/C3
    XNF_LOOP = 1ull << 9, // E0-E3
    XNF_XCHG = 1ull << 10, // 86/87, 90-97
    XNF_SETCC = 1ull << 11, // 0F 90-9F
    XNF_CONV = 1ull << 12, // 98/99
    XNF_STRING = 1ull << 13, // A4-A7, AA-AF
    XNF_INDIR = 1ull << 14, // FF(2)/FF(4) near indirect
    XNF_IMUL = 1ull << 15, // 0F AF, 69/6B, osize32: dest*src / rm*imm, CF/OF overflow
    XNF_MULDIV = 1ull << 16, // F6/F7 sub 4-7: MUL/IMUL/DIV/IDIV
    XNF_RDTSC = 1ull << 17, // 0F 31 RDTSC
    XNF_BITSCAN = 1ull << 18, // 0F BC/BD BSF/BSR
    XNF_BSWAP = 1ull << 19, // 0F C8-CF (osize32)
    XNF_DSHIFT = 1ull << 20, // 0F A4/A5/AC/AD SHLD/SHRD
    XNF_BT = 1ull << 21, // 0F A3/AB/B3/BB, 0F BA/4-7 BT/BTS/BTR/BTC
    XNF_XADD = 1ull << 22, // 0F C0/C1 XADD
    XNF_CMPXCHG = 1ull << 23, // 0F B0/B1 CMPXCHG
    XNF_CPUID = 1ull << 24, // 0F A2 CPUID
    XNF_CX8 = 1ull << 25, // 0F C7 /1 CMPXCHG8B m64
    XNF_INVD = 1ull << 26, // 0F 08/09 INVD/WBINVD, CPL-gated
    XNF_SEGRD = 1ull << 27, // 0x8C MOV r/m,Sreg
    XNF_P6SIMD = 1ull << 28,
    XNF_CMOV = 1ull << 29, // 0F 40-4F CMOVcc (unconditional source read, conditional GPR write)
    XNF_MMX = 1ull << 30,
    XNF_SSE = 1ull << 32,
    XNF_SEGLOAD = 1ull << 31, // MOV Sreg,r/m
    XNF_MISC = 1ull << 33, // DAA/DAS/AAA/AAS/AAM/AAD/SALC/XLAT
};

} // namespace X86
