#include "el1_host.h"

#if defined(__APPLE__) && defined(__aarch64__)
using el1::fault_context;
static_assert(offsetof(fault_context, gpr) == 0);
static_assert(offsetof(fault_context, sp) == 248);
static_assert(offsetof(fault_context, pc) == 256);
static_assert(offsetof(fault_context, pstate) == 264);
static_assert(offsetof(fault_context, fpcr) == 272);
static_assert(offsetof(fault_context, fpsr) == 280);
static_assert(offsetof(fault_context, simd_low) == 288);
static_assert(offsetof(fault_context, simd_high) == 544);
static_assert(sizeof(fault_context) == 800);

#define ALL_SIMD(M) M(0) M(1) M(2) M(3) M(4) M(5) M(6) M(7) \
    M(8) M(9) M(10) M(11) M(12) M(13) M(14) M(15) \
    M(16) M(17) M(18) M(19) M(20) M(21) M(22) M(23) \
    M(24) M(25) M(26) M(27) M(28) M(29) M(30) M(31)
#define SAVE_SIMD(n) \
    "str d" #n ", [sp, #(288 + 8 * " #n ")]\n" \
    "umov x9, v" #n ".d[1]\n" \
    "str x9, [sp, #(544 + 8 * " #n ")]\n"
#define RESTORE_SIMD(n) \
    "ldr d" #n ", [x30, #(288 + 8 * " #n ")]\n" \
    "ldr x9, [x30, #(544 + 8 * " #n ")]\n" \
    "ins v" #n ".d[1], x9\n"

asm(".globl _el1_resident_abort_entry\n"
    ".p2align 2\n"
    "_el1_resident_abort_entry:\n"
    // the 128-byte Darwin red zone
    "ldp x9, x17, [sp], #16\n"
    "sub sp, sp, #800\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "stp x10, x11, [sp, #80]\n"
    "stp x12, x13, [sp, #96]\n"
    "stp x14, x15, [sp, #112]\n"
    "stp x16, x17, [sp, #128]\n"
    "stp x18, x19, [sp, #144]\n"
    "stp x20, x21, [sp, #160]\n"
    "stp x22, x23, [sp, #176]\n"
    "stp x24, x25, [sp, #192]\n"
    "stp x26, x27, [sp, #208]\n"
    "stp x28, x29, [sp, #224]\n"
    "str x30, [sp, #240]\n"
    "add x9, sp, #928\n"
    "str x9, [sp, #248]\n"
    "mrs x9, ELR_EL1\n"
    "str x9, [sp, #256]\n"
    "mrs x9, SPSR_EL1\n"
    "str x9, [sp, #264]\n"
    "mrs x9, FPCR\n"
    "str x9, [sp, #272]\n"
    "mrs x9, FPSR\n"
    "str x9, [sp, #280]\n"
    ALL_SIMD(SAVE_SIMD)
    "mov x0, sp\n"
    "mrs x1, FAR_EL1\n"
    "mrs x2, ESR_EL1\n"
    "bl _el1_resident_data_abort\n"
    "cbz w0, 1f\n"
    "mov x0, sp\n"
    "b _el1_resume_fault_context\n"
    "1:\n"
    "mrs x20, ESR_EL1\n"
    "ldr x21, [sp, #256]\n"
    "mrs x22, FAR_EL1\n"
    "hvc #0xf\n"
    "b .\n"
    ".globl _el1_resume_fault_context\n"
    "_el1_resume_fault_context:\n"
    "mov x30, x0\n"
    // Nested faults/SVCs can replace ELR/SPSR.
    "ldr x9, [x30, #256]\n"
    "msr ELR_EL1, x9\n"
    "ldr x9, [x30, #264]\n"
    "msr SPSR_EL1, x9\n"
    "ldr x9, [x30, #272]\n"
    "msr FPCR, x9\n"
    "ldr x9, [x30, #280]\n"
    "msr FPSR, x9\n"
    "ldr x9, [x30, #248]\n"
    "mov sp, x9\n"
    ALL_SIMD(RESTORE_SIMD)
    "ldp x0, x1, [x30, #0]\n"
    "ldp x2, x3, [x30, #16]\n"
    "ldp x4, x5, [x30, #32]\n"
    "ldp x6, x7, [x30, #48]\n"
    "ldp x8, x9, [x30, #64]\n"
    "ldp x10, x11, [x30, #80]\n"
    "ldp x12, x13, [x30, #96]\n"
    "ldp x14, x15, [x30, #112]\n"
    "ldp x16, x17, [x30, #128]\n"
    "ldp x18, x19, [x30, #144]\n"
    "ldp x20, x21, [x30, #160]\n"
    "ldp x22, x23, [x30, #176]\n"
    "ldp x24, x25, [x30, #192]\n"
    "ldp x26, x27, [x30, #208]\n"
    "ldp x28, x29, [x30, #224]\n"
    "ldr x30, [x30, #240]\n"
    "eret\n"
    ".globl _el1_resident_abort_stubs_end\n"
    "_el1_resident_abort_stubs_end:\n"
    );
// The interrupted context goes below the red zone; the service runs with C's floating-point control.
asm(".globl _el1_in_place_entry\n"
    ".p2align 2\n"
    "_el1_in_place_entry:\n"
    "sub sp, sp, #928\n"
    "stp x0, x1, [sp, #0]\n"
    "stp x2, x3, [sp, #16]\n"
    "stp x4, x5, [sp, #32]\n"
    "stp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\n"
    "stp x10, x11, [sp, #80]\n"
    "stp x12, x13, [sp, #96]\n"
    "stp x14, x15, [sp, #112]\n"
    "stp x16, x17, [sp, #128]\n"
    "stp x18, x19, [sp, #144]\n"
    "stp x20, x21, [sp, #160]\n"
    "stp x22, x23, [sp, #176]\n"
    "stp x24, x25, [sp, #192]\n"
    "stp x26, x27, [sp, #208]\n"
    "stp x28, x29, [sp, #224]\n"
    "str x30, [sp, #240]\n"
    "add x9, sp, #928\n"
    "str x9, [sp, #248]\n"
    "mrs x9, ELR_EL1\n"
    "str x9, [sp, #256]\n"
    "mrs x9, SPSR_EL1\n"
    "str x9, [sp, #264]\n"
    "mrs x9, FPCR\n"
    "str x9, [sp, #272]\n"
    "mrs x9, FPSR\n"
    "str x9, [sp, #280]\n"
    ALL_SIMD(SAVE_SIMD)
    "msr FPCR, xzr\n"
    "mov x0, sp\n"
    "bl _el1_in_place_service\n"
    "mov x0, sp\n"
    "b _el1_resume_fault_context\n"
    ".globl _el1_in_place_stubs_end\n"
    "_el1_in_place_stubs_end:\n"
    );
#undef RESTORE_SIMD
#undef SAVE_SIMD
#undef ALL_SIMD
#endif
