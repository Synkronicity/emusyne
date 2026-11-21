#pragma once
#include "helpers/int.h"

namespace SH4 {

using mir_block_fn = void (*)(void *cpu);

#if defined(__aarch64__)
#  define SH4_JIT_HR_CPU "r19"
#  define SH4_JIT_HR_RET "r20"
#  define SH4_JIT_HR_NEXT "r21"
#  define SH4_JIT_HAVE_JCALL 1
// x22-x28 callee-saved; x11-x15 caller-saved, no ABI role; x2-x5 caller-saved argument-class;
// x8 indirect result, x16/x17 linker veneer scratch, x18 Apple.
#  define SH4_JIT_REGPIN_MAX 16
#  define SH4_JIT_RPIN_NCALLEE 7
#  define SH4_JIT_HR_RPIN_LIST "r22","r23","r24","r25","r26","r27","r28","r11","r12","r13","r14","r15","r2","r3","r4","r5"
#elif defined(__x86_64__)
#  define SH4_JIT_HR_CPU "rbx"
#  define SH4_JIT_HR_RET "r12"
#  define SH4_JIT_HR_NEXT "r13"
#  define SH4_JIT_HAVE_JCALL 1
#  ifdef _WIN32
     // the Win64 callee-saved pool is rbx/rbp/rsi/rdi/r12-r15; rsi/rdi are SysV argument regs.
#    define SH4_JIT_REGPIN_MAX 2
#    define SH4_JIT_RPIN_NCALLEE 2
#    define SH4_JIT_HR_RPIN_LIST "r14","r15"
#  else
#    define SH4_JIT_REGPIN_MAX 0
#    define SH4_JIT_RPIN_NCALLEE 0
#    define SH4_JIT_HR_RPIN_LIST
#  endif
#else
#  define SH4_JIT_HAVE_JCALL 0
#  define SH4_JIT_REGPIN_MAX 0
#  define SH4_JIT_RPIN_NCALLEE 0
#  define SH4_JIT_HR_RPIN_LIST
#endif

static inline void sh4_jit_enter(mir_block_fn fn, void *cpu, void *entry) {
#if defined(__aarch64__)
    register void *a0 asm("x0") = cpu;
    register void *a1 asm("x1") = entry;
    register mir_block_fn fr asm("x16") = fn;
    // x19-x28: callee-saved regs.
    asm volatile(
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
        "ldp x19, x20, [sp], #80"
        : "+r"(a0), "+r"(a1)
        : [fn] "r"(fr)
        : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
          "x15", "x17", "x30", "cc", "memory",
          "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
#elif defined(__x86_64__) && defined(_WIN32)
    register void *a0 asm("rcx") = cpu;
    register void *a1 asm("rdx") = entry;
    register mir_block_fn fr asm("rax") = fn;
    // rbx/r12/r13 plus r14/r15/rsi/rdi: Win64 callee-saved. 7 pushes (56) + 40 = 96 keeps 16-byte
    // alignment and the 32-byte Win64 shadow space.
    asm volatile(
        "push %%rbx\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "push %%r14\n\t"
        "push %%r15\n\t"
        "push %%rsi\n\t"
        "push %%rdi\n\t"
        "sub $40, %%rsp\n\t"
        "call *%[fn]\n\t"
        "add $40, %%rsp\n\t"
        "pop %%rdi\n\t"
        "pop %%rsi\n\t"
        "pop %%r15\n\t"
        "pop %%r14\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%rbx"
        : "+r"(a0), "+r"(a1)
        : [fn] "r"(fr)
        : "r8", "r9", "r10", "r11", "cc", "memory",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5");
#elif defined(__x86_64__)
    register void *a0 asm("rdi") = cpu;
    register void *a1 asm("rsi") = entry;
    register mir_block_fn fr asm("rax") = fn;
    asm volatile(
        "push %%rbx\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "sub $8, %%rsp\n\t"
        "call *%[fn]\n\t"
        "add $8, %%rsp\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%rbx"
        : "+r"(a0), "+r"(a1)
        : [fn] "r"(fr)
        : "rcx", "rdx", "r8", "r9", "r10", "r11", "cc", "memory",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#else
    reinterpret_cast<void (*)(void *, void *)>(fn)(cpu, entry);
#endif
}

struct sh4_mir_layout { i64 r, pc, sr, macl, mach, ram_base, pr, mc_ptr, fb0, fb1, fpul, gbr, page_ver, sched_ptr, sq,
                            vbr, ssr, spc, sgr, dbr, fpscr, rbank, fastmem_base,
                            mmu_win_base, mmu_bail_target, mmu_fault_pc, ihp, ccr, oc, dslice, clk_acc,
                            retired_instr,
                            net_off,
                            pteh, tlb_epoch, dxl_read, dxl_write; };

struct sh4_mir_link {
    u32 start_pc;
    const u32 *page_ver;
    u32 ver[3];
    u32 npages;
    u32 blk_off{};
    u32 lit_pg_mask{};
    void **edge_slot{};
    i64 cur_block_off{};
    i64 native_fi_off{};
    i64 sens_off{};
    i64 slice_off{};
    void *bake_block[2]{};
    void *bake_fi[2]{};
    u32 bake_va[2]{};
    u32 bake_gen[2]{};
    i64 native_gen_off{};
    u8 bake_unguarded{};
    u8 fd_omit{};
    u8 out_baked_mask{};
    u8 out_edge_kind{};
    u32 out_edge_va[2]{};
};

static const char *const sh4_rpin_hr[] = {SH4_JIT_HR_RPIN_LIST};
#if DC_CF_VERIFY
inline u64 g_cf_mismatch = 0;
inline u32 g_cf_mm_op = 0, g_cf_mm_blk = 0;
#endif
static constexpr u32 sh4_rpin_max = SH4_JIT_REGPIN_MAX;
inline u32 sh4_rpin_base = 0; // first pinned guest reg (option sh4_jit_regpin_base). base 0 pins R0..:
static inline bool sh4_rpinned(u32 i, u32 npin) { return i - sh4_rpin_base < npin; }

struct sh4_mir_dispatch {
    i64 cur_block;
    i64 fpscr;
    i64 sr;
    i64 page_ver;
    i64 b_start_off, b_byte_span, b_ver0, b_slice, b_sens, b_jit_state, b_jit_va, b_native_fi, b_link_next, b_link_alt, b_has_fpu;
    i64 b_edge_block, b_edge_va;
    i64 mmu_on;
    i64 nofast;
    i64 drv_fast;
    i64 b_valid, b_verified_gen;
    i64 b_code_prot;
    i64 tlb_epoch, pteh, ici_gen; // regs.PTEH.u: asid = low 8
    i64 vamap_hits;
};


} // namespace SH4
