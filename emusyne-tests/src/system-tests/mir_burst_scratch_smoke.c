#include "mir.h"
#include "mir-gen.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#if defined(__aarch64__)
#include <sys/wait.h>
#include <unistd.h>

static int exercise_scan_uses(void) {
  const char *source = "scan_uses: module\nblock: func\n"
      "global i64:ret:r20\nlocal i64:value\nmov value, 42\n"
      "use 5354572481054264146, -7, value\njret ret\nendfunc\nendmodule\n";
  /* The ordinary portable entry point must still reject nonportable USE. */
  pid_t child = fork();
  if (child < 0) return 1;
  if (child == 0) {
    if (!freopen("/dev/null", "w", stderr)) _exit(2);
    MIR_context_t ctx = MIR_init();
    MIR_scan_string(ctx, source);
    MIR_finish(ctx);
    _exit(0);
  }
  int status;
  if (waitpid(child, &status, 0) != child) return 1;
  int bad = !WIFEXITED(status) || WEXITSTATUS(status) != 1;
  MIR_context_t ctx = MIR_init();
  MIR_scan_string_with_uses(ctx, source);
  MIR_module_t mod = DLIST_HEAD(MIR_module_t, *MIR_get_module_list(ctx));
  MIR_item_t item = DLIST_HEAD(MIR_item_t, mod->items);
  unsigned uses = 0;
  for (MIR_insn_t insn = DLIST_HEAD(MIR_insn_t, item->u.func->insns); insn;
       insn = DLIST_NEXT(MIR_insn_t, insn)) {
    if (insn->code != MIR_USE) continue;
    ++uses;
    bad |= insn->nops != 3 || insn->ops[0].mode != MIR_OP_INT
        || insn->ops[0].u.i != INT64_C(5354572481054264146)
        || insn->ops[1].mode != MIR_OP_INT || insn->ops[1].u.i != -7
        || insn->ops[2].mode != MIR_OP_REG
        || strcmp(MIR_reg_name(ctx, insn->ops[2].u.reg, item->u.func), "value");
  }
  bad |= uses != 1;
  MIR_finish(ctx);
  printf("diagnostic USE reader: portable_reject=%d dependencies=%u %s\n",
         WIFEXITED(status) && WEXITSTATUS(status) == 1, uses, bad ? "FAIL" : "PASS");
  return bad;
}

static unsigned seam_notifications;
static unsigned seam_serial, seam_d_saves, seam_q_saves;
static uint64_t seam_saved_fp;
static void *last_seam;
static size_t last_seam_bytes;
static void observe_seam(void *data, void *code, size_t bytes, uint64_t live, size_t args) {
  (void)data;
  ++seam_notifications;
  ++seam_serial;
  last_seam = code;
  last_seam_bytes = bytes;
  seam_saved_fp |= live & UINT64_C(0xffffffff00000000);
  for (size_t off = 0; off + 4 <= bytes; off += 4) {
    uint32_t word;
    memcpy(&word, (char *)code + off, 4);
    /* No-stack-argument seams can carry their target in x9 throughout. */
    if (args == 0 && (word == 0xf9000be9u || word == 0xf9400ba9u)) abort();
    /* Only stores: unsigned single or offset pair to SP, ignoring register/offset fields. */
    seam_d_saves += (word & 0xffc003e0u) == 0xfd0003e0u
        || (word & 0xffc003e0u) == 0x6d0003e0u;
    seam_q_saves += (word & 0xffc003e0u) == 0x3d8003e0u
        || (word & 0xffc003e0u) == 0xad0003e0u;
  }
  const char *dir = getenv("MIR_BURST_CODE_DIR");
  if (!dir) return;
  char path[2048];
  /* Width-distinct thunks can have the same live mask/stack signature. */
  snprintf(path, sizeof path, "%s/seam-%u-%016llx-stack-%zu.bin", dir,
           seam_serial, (unsigned long long)live, args);
  FILE *out = fopen(path, "wb");
  if (!out || fwrite(code, 1, bytes, out) != bytes || fclose(out)) abort();
}

/* Model the embedder's once-per-burst host save. The block must keep SP/FP balanced,
   the return token/CPU pointer intact, and preserve its locals across the real C call. */
__attribute__((naked, noinline)) static void enter_burst(void *entry, uint64_t *cpu) {
  __asm__ volatile(
      "stp q8, q9, [sp, #-128]!\n"
      "stp q10, q11, [sp, #32]\n"
      "stp q12, q13, [sp, #64]\n"
      "stp q14, q15, [sp, #96]\n"
      "stp x19, x20, [sp, #-96]!\n"
      "stp x21, x22, [sp, #16]\n"
      "stp x23, x24, [sp, #32]\n"
      "stp x25, x26, [sp, #48]\n"
      "stp x27, x28, [sp, #64]\n"
      "stp x29, x30, [sp, #80]\n"
      "mov x29, sp\n"
      "mov x19, x1\n"
      "adr x20, 1f\n"
      "mov x30, x20\n"
      "mov x25, #25\n"
      "mov x26, #26\n"
      "mov x27, #27\n"
      "mov x28, #28\n"
      "fmov d8, x25\n"
      "fmov d9, x25\n"
      "fmov d10, x25\n"
      "fmov d11, x25\n"
      "fmov d12, x25\n"
      "fmov d13, x25\n"
      "fmov d14, x25\n"
      "fmov d15, x25\n"
      "br x0\n"
      "1:\n"
      "stp x25, x26, [x19, #320]\n"
      "stp x27, x28, [x19, #336]\n"
      "mov x8, sp\n"
      "sub x8, x8, x29\n"
      "str x8, [x19, #352]\n"
      "stp d8, d9, [x19, #384]\n"
      "stp d10, d11, [x19, #400]\n"
      "stp d12, d13, [x19, #416]\n"
      "stp d14, d15, [x19, #432]\n"
      "ldp x21, x22, [sp, #16]\n"
      "ldp x23, x24, [sp, #32]\n"
      "ldp x25, x26, [sp, #48]\n"
      "ldp x27, x28, [sp, #64]\n"
      "ldp x29, x30, [sp, #80]\n"
      "ldp x19, x20, [sp], #96\n"
      "ldp q14, q15, [sp, #96]\n"
      "ldp q12, q13, [sp, #64]\n"
      "ldp q10, q11, [sp, #32]\n"
      "ldp q8, q9, [sp], #128\n"
      "ret\n");
}

/* Verify the outer entry/exit promise, not merely whether a block changed scratch.
   Seed all callee GPRs and both lanes of every callee SIMD register before entering
   a complete chain; save a mismatch count into cpu[56]. */
__attribute__((naked, noinline)) static void check_external_abi(
    void *entry, uint64_t *cpu, void (*enter)(void *, uint64_t *)) {
  __asm__ volatile(
      "stp x19, x20, [sp, #-240]!\n"
      "stp x21, x22, [sp, #16]\n"
      "stp x23, x24, [sp, #32]\n"
      "stp x25, x26, [sp, #48]\n"
      "stp x27, x28, [sp, #64]\n"
      "stp x29, x30, [sp, #80]\n"
      "stp q8, q9, [sp, #96]\n"
      "stp q10, q11, [sp, #128]\n"
      "stp q12, q13, [sp, #160]\n"
      "stp q14, q15, [sp, #192]\n"
      "str x1, [sp, #224]\n"
      "mov x29, sp\n"
      "mov x19, #19\n"
      "mov x20, #20\n"
      "mov x21, #21\n"
      "mov x22, #22\n"
      "mov x23, #23\n"
      "mov x24, #24\n"
      "mov x25, #25\n"
      "mov x26, #26\n"
      "mov x27, #27\n"
      "mov x28, #28\n"
      "movi v8.16b, #0\n"
      "movi v9.16b, #0\n"
      "movi v10.16b, #0\n"
      "movi v11.16b, #0\n"
      "movi v12.16b, #0\n"
      "movi v13.16b, #0\n"
      "movi v14.16b, #0\n"
      "movi v15.16b, #0\n"
      "blr x2\n"
      "mov x3, #0\n"
      "cmp x19, #19\n"
      "cinc x3, x3, ne\n"
      "cmp x20, #20\n"
      "cinc x3, x3, ne\n"
      "cmp x21, #21\n"
      "cinc x3, x3, ne\n"
      "cmp x22, #22\n"
      "cinc x3, x3, ne\n"
      "cmp x23, #23\n"
      "cinc x3, x3, ne\n"
      "cmp x24, #24\n"
      "cinc x3, x3, ne\n"
      "cmp x25, #25\n"
      "cinc x3, x3, ne\n"
      "cmp x26, #26\n"
      "cinc x3, x3, ne\n"
      "cmp x27, #27\n"
      "cinc x3, x3, ne\n"
      "cmp x28, #28\n"
      "cinc x3, x3, ne\n"
      "umov x4, v8.d[0]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v8.d[1]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v9.d[0]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v9.d[1]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v10.d[0]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v10.d[1]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v11.d[0]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v11.d[1]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v12.d[0]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v12.d[1]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v13.d[0]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v13.d[1]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v14.d[0]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v14.d[1]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v15.d[0]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "umov x4, v15.d[1]\n"
      "cmp x4, #0\n"
      "cinc x3, x3, ne\n"
      "mov x4, sp\n"
      "cmp x4, x29\n"
      "cinc x3, x3, ne\n"
      "ldr x0, [sp, #224]\n"
      "str x3, [x0, #448]\n"
      "ldp q14, q15, [sp, #192]\n"
      "ldp q12, q13, [sp, #160]\n"
      "ldp q10, q11, [sp, #128]\n"
      "ldp q8, q9, [sp, #96]\n"
      "ldp x29, x30, [sp, #80]\n"
      "ldp x27, x28, [sp, #64]\n"
      "ldp x25, x26, [sp, #48]\n"
      "ldp x23, x24, [sp, #32]\n"
      "ldp x21, x22, [sp, #16]\n"
      "ldp x19, x20, [sp], #240\n"
      "ret\n");
}

/* Deliberately exercise the complete ordinary caller-clobber set instead of
   relying on whichever registers a tiny increment happened to use. */
__attribute__((noinline)) static void helper(uint64_t *cpu) {
  ++cpu[31];
  __asm__ volatile(
      "mov x0, #0\n"
      "mov x1, #0\n"
      "mov x2, #0\n"
      "mov x3, #0\n"
      "mov x4, #0\n"
      "mov x5, #0\n"
      "mov x6, #0\n"
      "mov x7, #0\n"
      "mov x8, #0\n"
      "mov x9, #0\n"
      "mov x10, #0\n"
      "mov x11, #0\n"
      "mov x12, #0\n"
      "mov x13, #0\n"
      "mov x14, #0\n"
      "mov x15, #0\n"
      "mov x16, #0\n"
      "mov x17, #0\n"
      "movi v0.16b, #0\n"
      "movi v1.16b, #0\n"
      "movi v2.16b, #0\n"
      "movi v3.16b, #0\n"
      "movi v4.16b, #0\n"
      "movi v5.16b, #0\n"
      "movi v6.16b, #0\n"
      "movi v7.16b, #0\n"
      "movi v16.16b, #0\n"
      "movi v17.16b, #0\n"
      "movi v18.16b, #0\n"
      "movi v19.16b, #0\n"
      "movi v20.16b, #0\n"
      "movi v21.16b, #0\n"
      "movi v22.16b, #0\n"
      "movi v23.16b, #0\n"
      "movi v24.16b, #0\n"
      "movi v25.16b, #0\n"
      "movi v26.16b, #0\n"
      "movi v27.16b, #0\n"
      "movi v28.16b, #0\n"
      "movi v29.16b, #0\n"
      "movi v30.16b, #0\n"
      "movi v31.16b, #0\n"
      "cmp xzr, xzr\n"
      : : : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31", "cc", "memory");
}

/* These directed bodies contain no inline data. Check the A64 load/store classes,
   not just SP adjustment: a red-zone/FP-relative spill is stack traffic too. */
static unsigned stack_memory_instructions(MIR_func_t fn) {
  unsigned count = 0;
  for (size_t offset = 0; offset + 4 <= fn->machine_code_len; offset += 4) {
    uint32_t word;
    memcpy(&word, (char *)fn->machine_code + offset, 4);
    unsigned base = (word >> 5) & 31;
    int single = (word & 0x3b000000u) == 0x39000000u
        || (word & 0x3b000000u) == 0x38000000u;
    int pair = (word & 0x3a000000u) == 0x28000000u;
    count += (single || pair) && (base == 29 || base == 31);
  }
  return count;
}

/* No genuine spills: both the leaf and the block with a returning C seam must
   have no block frame. Values live across the seam can occupy real callee-saved
   registers without preserving those registers' unrelated block-entry values. */
static int exercise_stack_free(int call_present, int take_call) {
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "frameless_test");
  MIR_item_t proto = MIR_new_proto(ctx, "helper_proto", 0, NULL, 1, MIR_T_P, "cpu");
  MIR_item_t item = MIR_new_func(ctx, "block", 0, NULL, 0);
  MIR_func_t fn = item->u.func;
  fn->aarch64_preserve_none_p = 1;
  fn->machine_code_seam = observe_seam;
  MIR_reg_t cpu = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "cpu", "r19");
  MIR_reg_t ret = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "ret", "r20");
  MIR_reg_t value = MIR_new_func_reg(ctx, fn, MIR_T_I64, "value");
  MIR_reg_t fvalue = MIR_new_func_reg(ctx, fn, MIR_T_D, "fvalue");
  MIR_reg_t test = MIR_new_func_reg(ctx, fn, MIR_T_I64, "test");
  MIR_label_t skip = MIR_new_label(ctx);
#define SAPP(...) MIR_append_insn(ctx, item, MIR_new_insn(ctx, __VA_ARGS__))
  SAPP(MIR_MOV, MIR_new_reg_op(ctx, value), MIR_new_mem_op(ctx, MIR_T_I64, 8, cpu, 0, 1));
  SAPP(MIR_DMOV, MIR_new_reg_op(ctx, fvalue), MIR_new_mem_op(ctx, MIR_T_D, 16, cpu, 0, 1));
  if (call_present) {
    SAPP(MIR_MOV, MIR_new_reg_op(ctx, test), MIR_new_mem_op(ctx, MIR_T_I64, 32*8, cpu, 0, 1));
    SAPP(MIR_BEQ, MIR_new_label_op(ctx, skip), MIR_new_reg_op(ctx, test), MIR_new_int_op(ctx, 0));
    MIR_append_insn(ctx, item,
                    MIR_new_call_insn(ctx, 3, MIR_new_ref_op(ctx, proto),
                                      MIR_new_int_op(ctx, (uintptr_t)helper),
                                      MIR_new_reg_op(ctx, cpu)));
    MIR_append_insn(ctx, item, skip);
  }
  SAPP(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, cpu, 0, 1), MIR_new_reg_op(ctx, value));
  SAPP(MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, 24, cpu, 0, 1), MIR_new_reg_op(ctx, fvalue));
  SAPP(MIR_JRET, MIR_new_reg_op(ctx, ret));
#undef SAPP
  MIR_finish_func(ctx);
  MIR_finish_module(ctx);
  MIR_load_module(ctx, mod);
  MIR_gen_init(ctx);
  MIR_gen_set_optimize_level(ctx, 2);
  MIR_link(ctx, MIR_set_gen_interface, NULL);
  void *entry = MIR_gen(ctx, item);
  unsigned stack_adjusts = 0;
  const char *dump_dir = getenv("MIR_BURST_CODE_DIR");
  if (dump_dir && !take_call) {
    char path[2048];
    snprintf(path, sizeof path, "%s/frameless-call-%d.bin", dump_dir, call_present);
    FILE *dump = fopen(path, "wb");
    if (!dump || fwrite(fn->machine_code, 1, fn->machine_code_len, dump) != fn->machine_code_len)
      abort();
    if (fclose(dump)) abort();
  }
  for (size_t offset = 0; offset + 4 <= fn->machine_code_len; offset += 4) {
    uint32_t word;
    memcpy(&word, (char *)fn->machine_code + offset, 4);
    /* ADD/SUB immediate with SP as both source and destination. */
    stack_adjusts += (word & 0x1f0003ffu) == 0x110003ffu;
  }
  uint64_t data[64] = {0};
  data[1] = 123;
  double fp = 42.5;
  memcpy(&data[2], &fp, sizeof fp);
  data[32] = take_call;
  check_external_abi(entry, data, enter_burst);
  unsigned stack_memory = stack_memory_instructions(fn);
  const int bad = stack_adjusts || stack_memory || data[0] != 123 || data[2] != data[3]
      || data[31] != (unsigned)(call_present && take_call) || data[44] != 0 || data[56] != 0;
  printf("frameless call_present=%d taken=%d bytes=%zu SP_adjusts=%u stack_memory=%u %s\n",
         call_present, take_call, fn->machine_code_len, stack_adjusts, stack_memory,
         bad ? "FAIL" : "PASS");
  MIR_gen_finish(ctx);
  MIR_finish(ctx);
  return bad;
}

/* Follow the same FP-record/continuation rule as helper-fault recovery, with no
   production metadata stores. The helper's caller is the seam, not the JIT body:
   recovery must walk through that record to find the original native return PC. */
__attribute__((noinline)) static void probe_helper_frames(uint64_t *cpu) {
  uintptr_t frame = (uintptr_t)__builtin_frame_address(0);
  for (unsigned depth = 0; depth < 16 && frame && !(frame & 7); ++depth) {
    uintptr_t parent, pc;
    memcpy(&parent, (const void *)frame, sizeof parent);
    memcpy(&pc, (const void *)(frame + sizeof parent), sizeof pc);
    if (pc >= (uintptr_t)last_seam && pc < (uintptr_t)last_seam + last_seam_bytes)
      ++cpu[13];
    if (pc >= cpu[8] && pc < cpu[9]) {
      cpu[11] = pc;
      cpu[12] = depth;
      cpu[15] = cpu[10] >= pc && cpu[10] - pc <= 64 && !((cpu[10] - pc) & 3);
      return;
    }
    if (parent <= frame || parent - frame > (1u << 20) || (parent & 15)) return;
    frame = parent;
  }
}

__attribute__((noinline)) static void frame_helper(uint64_t *cpu) {
  probe_helper_frames(cpu);
  ++cpu[31];  /* Keep a real C frame above the seam, not a tail call. */
  __asm__ volatile("" : : : "memory");
}

__attribute__((noinline)) static void frame_stack_helper(
    uint64_t *cpu, uint64_t a, uint64_t b, uint64_t c, uint64_t d,
    uint64_t e, uint64_t f, uint64_t g, uint64_t h) {
  probe_helper_frames(cpu);
  cpu[14] = a + b + c + d + e + f + g + h;
  ++cpu[31];
  __asm__ volatile("" : : : "memory");
}

struct continuation_marker { size_t offset; unsigned count; };
static void observe_continuation(void *opaque, uint64_t id, size_t offset,
                                 MIR_reg_t reg, MIR_insn_t insn) {
  (void)reg; (void)insn;
  struct continuation_marker *marker = opaque;
  if (id != 23) abort();
  marker->offset = offset;
  ++marker->count;
}

static int exercise_helper_continuation(unsigned opt, int stack_args, unsigned pressure) {
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "helper_continuation");
  MIR_var_t args[9] = {{.name="cpu", .type=MIR_T_P}};
  for (unsigned n = 1; n < 9; ++n)
    args[n] = (MIR_var_t){.name="arg", .type=MIR_T_I64};
  unsigned nargs = stack_args ? 9 : 1;
  MIR_item_t proto = MIR_new_proto_arr(ctx, "helper", 0, NULL, nargs, args);
  MIR_item_t item = MIR_new_func(ctx, "block", 0, NULL, 0);
  MIR_func_t fn = item->u.func;
  struct continuation_marker marker = {0};
  fn->aarch64_preserve_none_p = 1;
  fn->machine_code_seam = observe_seam;
  fn->machine_code_marker = observe_continuation;
  fn->machine_code_marker_data = &marker;
  MIR_reg_t cpu = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "cpu", "r19");
  MIR_reg_t ret = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "ret", "r20");
  MIR_reg_t live[64];
  for (unsigned n = 0; n < pressure; ++n) {
    char name[32];
    snprintf(name, sizeof name, "live_%u", n);
    live[n] = MIR_new_func_reg(ctx, fn, MIR_T_I64, name);
    MIR_append_insn(ctx, item, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, live[n]),
        MIR_new_mem_op(ctx, MIR_T_I64, (64 + n) * 8, cpu, 0, 1)));
  }
  MIR_op_t call[11] = {MIR_new_ref_op(ctx, proto),
      MIR_new_int_op(ctx, stack_args ? (uintptr_t)frame_stack_helper : (uintptr_t)frame_helper),
      MIR_new_reg_op(ctx, cpu)};
  for (unsigned n = 1; n < nargs; ++n) call[n+2] = MIR_new_int_op(ctx, n);
  MIR_append_insn(ctx, item, MIR_new_insn_arr(ctx, MIR_CALL, nargs+2, call));
  MIR_op_t marker_ops[] = {MIR_new_int_op(ctx, MIR_USE_PROFILE_MARKER), MIR_new_int_op(ctx, 23)};
  MIR_append_insn(ctx, item, MIR_new_insn_arr(ctx, MIR_USE, 2, marker_ops));
  for (unsigned n = 1; n < pressure; ++n)
    MIR_append_insn(ctx, item, MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, live[0]),
        MIR_new_reg_op(ctx, live[0]), MIR_new_reg_op(ctx, live[n])));
  MIR_append_insn(ctx, item, MIR_new_insn(ctx, MIR_MOV,
      MIR_new_mem_op(ctx, MIR_T_I64, 0, cpu, 0, 1),
      pressure ? MIR_new_reg_op(ctx, live[0]) : MIR_new_int_op(ctx, 123)));
  MIR_append_insn(ctx, item, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, ret)));
  MIR_finish_func(ctx);
  MIR_finish_module(ctx);
  MIR_load_module(ctx, mod);
  MIR_gen_init(ctx);
  MIR_gen_set_optimize_level(ctx, opt);
  last_seam = NULL;
  last_seam_bytes = 0;
  MIR_link(ctx, MIR_set_gen_interface, NULL);
  void *entry = MIR_gen(ctx, item);
  uint64_t data[128] = {0};
  for (unsigned n = 0; n < pressure; ++n) data[64 + n] = n + 1;
  data[8] = (uintptr_t)fn->machine_code;
  data[9] = data[8] + fn->machine_code_len;
  data[10] = data[8] + marker.offset;
  check_external_abi(entry, data, enter_burst);
  int bad = marker.count != 1 || !last_seam || !data[15] || data[12] < 1
      || data[13] != 1 || data[31] != 1
      || data[0] != (pressure ? pressure * (pressure + 1) / 2 : 123)
      || data[44] || data[56] || data[14] != (stack_args ? 36 : 0);
  unsigned stack_memory = stack_memory_instructions(fn);
  if (opt == 2 && !stack_args && !pressure) bad |= stack_memory != 0;
  uint64_t delta = data[10] - data[11], depth = data[12];
  /* Negative control: a marker outside the recovery search must not "match". */
  data[10] += 128;
  data[15] = 0;
  check_external_abi(entry, data, enter_burst);
  bad |= data[15] != 0 || data[31] != 2 || data[44] || data[56];
  printf("helper continuation opt=%u stack_args=%d pressure=%u depth=%llu delta=%llu stack_memory=%u %s\n",
         opt, stack_args, pressure, (unsigned long long)depth, (unsigned long long)delta,
         stack_memory, bad ? "FAIL" : "PASS");
  MIR_gen_finish(ctx);
  MIR_finish(ctx);
  return bad;
}

/* C preserves d8, but is free to destroy its upper lane. */
__attribute__((noinline)) static void clobber_upper(uint64_t *cpu) {
  helper(cpu);
  __asm__ volatile("movi v8.16b, #0" : : : "v8");
}

__attribute__((naked, noinline)) static void unprotected_seam(void) {
  __asm__ volatile("br x9");
}

/* Invoke a full-width seam directly, with live data in BOTH lanes. The seam ABI
   takes its C target in x9; x10 is its scratch call register. */
__attribute__((naked, noinline)) static void check_wide_seam(
    void *seam, uint64_t *cpu, void (*callee)(uint64_t *)) {
  __asm__ volatile(
      "stp x19, x30, [sp, #-32]!\n"
      "str q8, [sp, #16]\n"
      "mov x10, x0\n"
      "mov x19, x1\n"
      "mov x0, x1\n"
      "mov x9, x2\n"
      "movi v8.16b, #0x5a\n"
      "blr x10\n"
      "str q8, [x19]\n"
      "ldr q8, [sp, #16]\n"
      "ldp x19, x30, [sp], #32\n"
      "ret\n");
}

/* Twenty-four scalar values live across a destructive C call reach both FP
   banks when unreserved (and force genuine spills with the x87 bank reserved).
   Optimized seams save caller scalars as D and omit callee scalars entirely;
   levels zero/one have unknown widths and must still preserve full Q, including v8. */
static int exercise_seam_width(unsigned opt, int single) {
  enum { value_count = 24 };
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "seam_width");
  MIR_item_t proto = MIR_new_proto(ctx, "helper_proto", 0, NULL, 1, MIR_T_P, "cpu");
  MIR_item_t item = MIR_new_func(ctx, "block", 0, NULL, 0);
  MIR_func_t fn = item->u.func;
  fn->aarch64_preserve_none_p = 1;
  fn->machine_code_seam = observe_seam;
  MIR_reg_t cpu = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "cpu", "r19");
  MIR_reg_t ret = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "ret", "r20");
  MIR_reg_t values[value_count];
  MIR_type_t type = single ? MIR_T_F : MIR_T_D;
  MIR_insn_code_t mov = single ? MIR_FMOV : MIR_DMOV;
  for (unsigned n = 0; n < value_count; ++n) {
    char name[32];
    snprintf(name, sizeof name, "value%u", n);
    values[n] = MIR_new_func_reg(ctx, fn, type, name);
    MIR_append_insn(ctx, item, MIR_new_insn(ctx, mov, MIR_new_reg_op(ctx, values[n]),
        MIR_new_mem_op(ctx, type, n*8, cpu, 0, 1)));
  }
  MIR_append_insn(ctx, item, MIR_new_call_insn(ctx, 3, MIR_new_ref_op(ctx, proto),
      MIR_new_int_op(ctx, (uintptr_t)clobber_upper), MIR_new_reg_op(ctx, cpu)));
  for (unsigned n = 0; n < value_count; ++n)
    MIR_append_insn(ctx, item, MIR_new_insn(ctx, mov,
        MIR_new_mem_op(ctx, type, (64+n)*8, cpu, 0, 1), MIR_new_reg_op(ctx, values[n])));
  MIR_append_insn(ctx, item, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, ret)));
  MIR_finish_func(ctx);
  MIR_finish_module(ctx);
  MIR_load_module(ctx, mod);
  MIR_gen_init(ctx);
  MIR_gen_set_optimize_level(ctx, opt);
  seam_d_saves = seam_q_saves = 0;
  seam_saved_fp = 0;
  last_seam = NULL;
  MIR_link(ctx, MIR_set_gen_interface, NULL);
  void *entry = MIR_gen(ctx, item);
  unsigned callee_scalar_outputs = 0;
  for (size_t off = 0; off + 4 <= fn->machine_code_len; off += 4) {
    uint32_t word;
    memcpy(&word, (char *)fn->machine_code + off, 4);
    unsigned reg = word & 31, base = (word >> 5) & 31;
    callee_scalar_outputs += base == 19 && reg >= 8 && reg <= 15
        && ((word & 0xffc00000u) == 0xfd000000u
            || (word & 0xffc00000u) == 0xbd000000u);
  }
  uint64_t data[96] = {0};
  for (unsigned n = 0; n < value_count; ++n) {
    if (single) { float v = n + 0.25f; memcpy(&data[n], &v, sizeof v); }
    else { double v = n + 0.25; memcpy(&data[n], &v, sizeof v); }
  }
  check_external_abi(entry, data, enter_burst);
  int bad = memcmp(data, data+64, value_count*8) != 0 || data[31] != 1 || data[56] != 0;
  if (opt >= 2) {
    bad |= !seam_d_saves || seam_q_saves != 0
        || (seam_saved_fp & UINT64_C(0x0000ff0000000000)) != 0;
  } else {
    bad |= seam_d_saves != 0 || !seam_q_saves || !last_seam;
    if (last_seam) {
      /* Prove the fixture actually destroys the upper half without the thunk. */
      check_wide_seam((void *)unprotected_seam, data, clobber_upper);
      bad |= data[0] != UINT64_C(0x5a5a5a5a5a5a5a5a) || data[1] != 0;
      check_wide_seam(last_seam, data, clobber_upper);
      bad |= data[0] != UINT64_C(0x5a5a5a5a5a5a5a5a) || data[1] != data[0];
    }
  }
  printf("seam-width opt=%u scalar=%s D_stores=%u Q_stores=%u callee_scalar_outputs=%u %s\n",
         opt, single ? "F" : "D", seam_d_saves, seam_q_saves, callee_scalar_outputs,
         bad ? "FAIL" : "PASS");
  MIR_gen_finish(ctx);
  MIR_finish(ctx);
  return bad;
}

static uint64_t sum_stack(uint64_t *cpu, uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                          uint64_t e, uint64_t f, uint64_t g, uint64_t h, uint64_t i,
                          uint64_t j, uint64_t k, uint64_t l) {
  helper(cpu);
  return a+b+c+d+e+f+g+h+i+j+k+l;
}

static double sum_fp_stack(uint64_t *cpu, double a, double b, double c, double d,
                           double e, double f, double g, double h, double i, double j) {
  helper(cpu);
  return a+b+c+d+e+f+g+h+i+j;
}

typedef struct { uint64_t a, b; } int_pair;
typedef struct { double a, b; } fp_pair;
static int_pair return_int_pair(uint64_t *cpu, uint64_t a, uint64_t b) {
  helper(cpu);
  return (int_pair){a+7, b+11};
}

static fp_pair return_fp_pair(uint64_t *cpu, double a, double b) {
  helper(cpu);
  return (fp_pair){a+7, b+11};
}

static uint64_t sum_variadic(uint64_t *cpu, uint64_t count, ...) {
  va_list ap;
  va_start(ap, count);
  uint64_t sum = 0;
  for (uint64_t n = 0; n < count; ++n) sum += va_arg(ap, uint64_t);
  va_end(ap);
  helper(cpu);
  return sum;
}

typedef struct { uint64_t words[20]; } large_argument;
static uint64_t sum_aggregate(uint64_t *cpu, large_argument value) {
  helper(cpu);
  uint64_t sum = 0;
  for (unsigned n = 0; n < 20; ++n) sum += value.words[n];
  return sum;
}

/* Exercise integer/FP stack arguments, multiple return registers and a >4KiB
   Darwin variadic argument area. Nested helper calls destroy the caller bank. */
static int exercise_signature(unsigned kind, unsigned opt) {
  const unsigned variadic_count = 600;
  const unsigned values = kind == 0 ? 12 : kind == 1 ? 10 : kind == 4 ? variadic_count : 2;
  const unsigned nres = kind == 2 || kind == 3 ? 2 : 1;
  const unsigned fp = kind == 1 || kind == 3;
  const unsigned nargs = kind >= 4 ? 2 : values + 1;
  MIR_type_t results[2] = {fp ? MIR_T_D : MIR_T_I64, fp ? MIR_T_D : MIR_T_I64};
  MIR_var_t args[16];
  args[0] = (MIR_var_t){.name="cpu", .type=MIR_T_P};
  for (unsigned n = 1; n < nargs; ++n)
    args[n] = (MIR_var_t){.name="arg", .type=fp ? MIR_T_D : MIR_T_I64};
  if (kind == 5) args[1] = (MIR_var_t){.name="aggregate", .type=MIR_T_BLK,
                                      .size=sizeof(large_argument)};
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "signature_test");
  MIR_item_t proto = kind == 4
      ? MIR_new_vararg_proto_arr(ctx, "helper", nres, results, nargs, args)
      : MIR_new_proto_arr(ctx, "helper", nres, results, nargs, args);
  MIR_item_t item = MIR_new_func(ctx, "block", 0, NULL, 0);
  MIR_func_t fn = item->u.func;
  fn->aarch64_preserve_none_p = 1;
  fn->machine_code_seam = observe_seam;
  MIR_reg_t cpu = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "cpu", "r19");
  MIR_reg_t ret = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "ret", "r20");
  MIR_reg_t result[2];
  for (unsigned n = 0; n < nres; ++n)
    result[n] = MIR_new_func_reg(ctx, fn, results[n], n ? "result1" : "result0");
  void *function = kind == 0 ? (void *)sum_stack : kind == 1 ? (void *)sum_fp_stack
      : kind == 2 ? (void *)return_int_pair : kind == 3 ? (void *)return_fp_pair
      : kind == 4 ? (void *)sum_variadic : (void *)sum_aggregate;
  unsigned nops = kind == 5 ? 2+nres+2 : 2 + nres + 1 + values + (kind == 4);
  MIR_op_t *ops = malloc(nops * sizeof(*ops));
  unsigned pos = 0;
  ops[pos++] = MIR_new_ref_op(ctx, proto);
  ops[pos++] = MIR_new_int_op(ctx, (uintptr_t)function);
  for (unsigned n = 0; n < nres; ++n) ops[pos++] = MIR_new_reg_op(ctx, result[n]);
  ops[pos++] = MIR_new_reg_op(ctx, cpu);
  if (kind == 4) ops[pos++] = MIR_new_int_op(ctx, variadic_count);
  if (kind == 5)
    ops[pos++] = MIR_new_mem_op(ctx, MIR_T_BLK, sizeof(large_argument), cpu, 0, 1);
  else
    for (unsigned n = 0; n < values; ++n)
      ops[pos++] = fp ? MIR_new_double_op(ctx, n+1.0) : MIR_new_int_op(ctx, n+1);
  if (pos != nops) abort();
  MIR_append_insn(ctx, item, MIR_new_insn_arr(ctx, MIR_CALL, nops, ops));
  free(ops);
  for (unsigned n = 0; n < nres; ++n)
    MIR_append_insn(ctx, item, MIR_new_insn(ctx, fp ? MIR_DMOV : MIR_MOV,
        MIR_new_mem_op(ctx, results[n], n*8, cpu, 0, 1), MIR_new_reg_op(ctx, result[n])));
  MIR_append_insn(ctx, item, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, ret)));
  MIR_finish_func(ctx);
  MIR_finish_module(ctx);
  MIR_load_module(ctx, mod);
  MIR_gen_init(ctx);
  MIR_gen_set_optimize_level(ctx, opt);
  MIR_link(ctx, MIR_set_gen_interface, NULL);
  void *entry = MIR_gen(ctx, item);
  uint64_t data[64] = {0};
  if (kind == 5) for (unsigned n = 0; n < 20; ++n) data[n] = n+1;
  check_external_abi(entry, data, enter_burst);
  double f0, f1;
  memcpy(&f0, &data[0], 8);
  memcpy(&f1, &data[1], 8);
  const int bad = data[31] != 1 || data[44] || data[56]
      || (kind == 0 && data[0] != 78) || (kind == 1 && f0 != 55)
      || (kind == 2 && (data[0] != 8 || data[1] != 13))
      || (kind == 3 && (f0 != 8 || f1 != 13))
      || (kind == 4 && data[0] != (uint64_t)variadic_count*(variadic_count+1)/2)
      || (kind == 5 && data[0] != 210);
  printf("seam signature=%u opt=%u bytes=%zu calls=%llu %s\n", kind, opt,
         fn->machine_code_len, (unsigned long long)data[31], bad ? "FAIL" : "PASS");
  MIR_gen_finish(ctx);
  MIR_finish(ctx);
  return bad;
}

static int exercise_seam_sharing(void) {
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "shared_seam_test");
  MIR_item_t proto = MIR_new_proto(ctx, "helper", 0, NULL, 1, MIR_T_P, "cpu");
  MIR_item_t items[2];
  for (unsigned n = 0; n < 2; ++n) {
    items[n] = MIR_new_func(ctx, n ? "second" : "first", 0, NULL, 0);
    MIR_func_t fn = items[n]->u.func;
    fn->aarch64_preserve_none_p = 1;
    fn->machine_code_seam = observe_seam;
    MIR_reg_t cpu = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "cpu", "r19");
    MIR_reg_t ret = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "ret", "r20");
    MIR_append_insn(ctx, items[n], MIR_new_call_insn(ctx, 3, MIR_new_ref_op(ctx, proto),
        MIR_new_int_op(ctx, (uintptr_t)helper), MIR_new_reg_op(ctx, cpu)));
    MIR_append_insn(ctx, items[n], MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, ret)));
    MIR_finish_func(ctx);
  }
  MIR_finish_module(ctx);
  MIR_load_module(ctx, mod);
  MIR_gen_init(ctx);
  MIR_gen_set_optimize_level(ctx, 2);
  seam_notifications = 0;
  MIR_link(ctx, MIR_set_gen_interface, NULL);
  int bad = 0;
  for (unsigned n = 0; n < 2; ++n) {
    void *entry = MIR_gen(ctx, items[n]);
    uint64_t data[64] = {0};
    check_external_abi(entry, data, enter_burst);
    bad |= data[31] != 1 || data[44] || data[56];
  }
  bad |= seam_notifications != 1;
  printf("shared seam functions=2 published=%u %s\n", seam_notifications, bad ? "FAIL" : "PASS");
  MIR_gen_finish(ctx);
  MIR_finish(ctx);
  return bad;
}

static void *reentrant_entry;
static unsigned reentrant_failures;
static void reentrant_helper(uint64_t *cpu) {
  uint64_t nested[64] = {0};
  check_external_abi(reentrant_entry, nested, enter_burst);
  reentrant_failures += nested[31] != 1 || nested[44] || nested[56];
  helper(cpu);
}

static int exercise(int enabled, int take_helper, unsigned iterations, int ordinary) {
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "burst_test");
  MIR_item_t proto = MIR_new_proto(ctx, "helper_proto", 0, NULL, 1, MIR_T_P, "cpu");
  MIR_item_t item = MIR_new_func(ctx, "block", 0, NULL, 0);
  MIR_func_t fn = item->u.func;
  fn->aarch64_preserve_none_p = enabled;
  fn->machine_code_seam = observe_seam;
  MIR_reg_t cpu = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "cpu", "r19");
  MIR_reg_t ret = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "ret", "r20");
  /* Match the active embedder's reserved callee-saved carriers. */
  for (unsigned n = 21; n <= 24; ++n) {
    char name[16], reg[8];
    snprintf(name, sizeof name, "pin%u", n);
    snprintf(reg, sizeof reg, "r%u", n);
    MIR_new_global_func_reg(ctx, fn, MIR_T_I64, name, reg);
  }
  MIR_reg_t values[12], sum = MIR_new_func_reg(ctx, fn, MIR_T_I64, "sum");
  MIR_reg_t fvalues[8], fsum = MIR_new_func_reg(ctx, fn, MIR_T_D, "fsum");
  MIR_reg_t count = MIR_new_func_reg(ctx, fn, MIR_T_I64, "count");
  MIR_reg_t target = MIR_new_func_reg(ctx, fn, MIR_T_I64, "target");
  MIR_label_t no_call = MIR_new_label(ctx), finished = MIR_new_label(ctx);
  MIR_label_t start = MIR_new_label(ctx);
#define R(r) MIR_new_reg_op(ctx, (r))
#define I(i) MIR_new_int_op(ctx, (i))
#define M(i) MIR_new_mem_op(ctx, MIR_T_I64, (i)*8, cpu, 0, 1)
#define APP(code, ...) do { \
    MIR_op_t ops[] = {__VA_ARGS__}; \
    MIR_append_insn(ctx, item, MIR_new_insn_arr(ctx, code, sizeof ops / sizeof ops[0], ops)); \
  } while (0)
  if (ordinary && iterations > 1) MIR_append_insn(ctx, item, start);
  for (unsigned n = 0; n < 12; ++n) {
    char name[16];
    snprintf(name, sizeof name, "value%u", n);
    values[n] = MIR_new_func_reg(ctx, fn, MIR_T_I64, name);
    APP(MIR_MOV, R(values[n]), M(n+1));
  }
  for (unsigned n = 0; n < 8; ++n) {
    char name[16];
    snprintf(name, sizeof name, "fvalue%u", n);
    fvalues[n] = MIR_new_func_reg(ctx, fn, MIR_T_D, name);
    APP(MIR_DMOV, R(fvalues[n]), MIR_new_mem_op(ctx, MIR_T_D, (16+n)*8, cpu, 0, 1));
  }
  APP(MIR_MOV, R(count), M(32));
  APP(MIR_BEQ, MIR_new_label_op(ctx, no_call), R(count), I(0));
  APP(MIR_CALL, MIR_new_ref_op(ctx, proto),
      I((uintptr_t)(reentrant_entry ? reentrant_helper : helper)), R(cpu));
  MIR_append_insn(ctx, item, no_call);
  APP(MIR_MOV, R(sum), I(0));
  for (unsigned n = 0; n < 12; ++n) APP(MIR_ADD, R(sum), R(sum), R(values[n]));
  APP(MIR_MOV, M(0), R(sum));
  APP(MIR_DMOV, R(fsum), MIR_new_double_op(ctx, 0.0));
  for (unsigned n = 0; n < 8; ++n) APP(MIR_DADD, R(fsum), R(fsum), R(fvalues[n]));
  APP(MIR_DMOV, MIR_new_mem_op(ctx, MIR_T_D, 30*8, cpu, 0, 1), R(fsum));
  APP(MIR_MOV, R(count), M(34));
  APP(MIR_SUB, R(count), R(count), I(1));
  APP(MIR_MOV, M(34), R(count));
  APP(MIR_BEQ, MIR_new_label_op(ctx, finished), R(count), I(0));
  if (ordinary) {
    APP(MIR_JMP, MIR_new_label_op(ctx, iterations > 1 ? start : finished));
  } else {
    APP(MIR_MOV, R(target), M(35));
    APP(MIR_JRET, R(target));
  }
  MIR_append_insn(ctx, item, finished);
  if (ordinary)
    MIR_append_insn(ctx, item, MIR_new_ret_insn(ctx, 0));
  else
    APP(MIR_JRET, R(ret));
  MIR_finish_func(ctx);
  MIR_finish_module(ctx);
  MIR_load_module(ctx, mod);
  MIR_gen_init(ctx);
  MIR_gen_set_optimize_level(ctx, 2);
  if (getenv("MIR_BURST_REPRO_RET_LOOP")) {
    MIR_gen_set_debug_file(ctx, stderr);
    MIR_gen_set_debug_level(ctx, 2);
  }
  MIR_link(ctx, MIR_set_gen_interface, NULL);
  void *entry = MIR_gen(ctx, item);
  const char *dump_dir = getenv("MIR_BURST_CODE_DIR");
  if (dump_dir && !take_helper) {
    char path[2048];
    snprintf(path, sizeof path, "%s/burst-%d-ret-%d.bin", dump_dir, enabled, ordinary);
    FILE *dump = fopen(path, "wb");
    if (!dump || fwrite(fn->machine_code, 1, fn->machine_code_len, dump) != fn->machine_code_len)
      abort();
    if (fclose(dump)) abort();
  }
  uint64_t data[64] = {0};
  for (unsigned n = 1; n <= 12; ++n) data[n] = n;
  for (unsigned n = 0; n < 8; ++n) {
    const double value = n + 1.0;
    memcpy(&data[16+n], &value, sizeof value);
  }
  data[32] = take_helper;
  data[34] = iterations;
  data[35] = (uintptr_t)entry;
  check_external_abi(entry, data, enter_burst);
  int changed = 0;
  for (unsigned n = 0; n < 4; ++n) changed |= data[40+n] != 25+n;
  int fp_changed = 0;
  for (unsigned n = 0; n < 8; ++n) fp_changed |= data[48+n] != 25;
  double fresult;
  memcpy(&fresult, &data[30], sizeof fresult);
  const unsigned stack_memory = stack_memory_instructions(fn);
  const int bad = (enabled && !ordinary && stack_memory)
      || data[0] != 78 || data[31] != (take_helper ? iterations : 0)
      || fresult != 36.0 || data[34] != 0 || data[44] != 0 || data[56] != 0
      /* Preserve-none permits scratch destruction; an allocator which avoids a
         register is equally correct. Ordinary ABI entry must still preserve it. */
      || ((!enabled || ordinary) && (changed || fp_changed));
  printf("preserve_none=%d ordinary=%d helper=%d chain=%u bytes=%zu sum=%llu calls=%llu SPdelta=%llu scratch_changed=%d FP_changed=%d stack_memory=%u %s\n",
         enabled, ordinary, take_helper, iterations, fn->machine_code_len,
         (unsigned long long)data[0], (unsigned long long)data[31],
         (unsigned long long)data[44], changed, fp_changed, stack_memory, bad ? "FAIL" : "PASS");
  MIR_gen_finish(ctx);
  MIR_finish(ctx);
  return bad;
}

/* A helper may enter another native chain. Its once-per-chain host preservation
   must compose with the suspended outer seam, including the outer live FP bank. */
static int exercise_reentry(void) {
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "reentry_test");
  MIR_item_t proto = MIR_new_proto(ctx, "helper", 0, NULL, 1, MIR_T_P, "cpu");
  MIR_item_t item = MIR_new_func(ctx, "inner", 0, NULL, 0);
  MIR_func_t fn = item->u.func;
  fn->aarch64_preserve_none_p = 1;
  fn->machine_code_seam = observe_seam;
  MIR_reg_t cpu = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "cpu", "r19");
  MIR_reg_t ret = MIR_new_global_func_reg(ctx, fn, MIR_T_I64, "ret", "r20");
  MIR_append_insn(ctx, item, MIR_new_call_insn(ctx, 3, MIR_new_ref_op(ctx, proto),
      MIR_new_int_op(ctx, (uintptr_t)helper), MIR_new_reg_op(ctx, cpu)));
  MIR_append_insn(ctx, item, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, ret)));
  MIR_finish_func(ctx);
  MIR_finish_module(ctx);
  MIR_load_module(ctx, mod);
  MIR_gen_init(ctx);
  MIR_gen_set_optimize_level(ctx, 2);
  MIR_link(ctx, MIR_set_gen_interface, NULL);
  reentrant_entry = MIR_gen(ctx, item);
  reentrant_failures = 0;
  int bad = exercise(1, 1, 10000, 0);
  bad |= reentrant_failures != 0;
  reentrant_entry = NULL;
  printf("nested native chains=10000 ABI_failures=%u %s\n",
         reentrant_failures, bad ? "FAIL" : "PASS");
  MIR_gen_finish(ctx);
  MIR_finish(ctx);
  return bad;
}
#endif

int main(void) {
#if defined(__aarch64__)
  /* Retained minimization of a generator crash observed with the ABI disabled.
     Opt-in so the ABI smoke remains usable. */
  if (getenv("MIR_BURST_REPRO_RET_LOOP")) return exercise(0, 0, 10000, 1);
  int failures = 0;
  failures += exercise_scan_uses();
  failures += exercise_stack_free(0, 0);
  failures += exercise_stack_free(1, 0);
  failures += exercise_stack_free(1, 1);
  failures += exercise_seam_sharing();
  for (unsigned opt = 0; opt <= 2; ++opt)
    for (int stack = 0; stack <= 1; ++stack) {
      const unsigned pressures[] = {0, 8, 16, 32, 64};
      for (unsigned n = 0; n < sizeof pressures / sizeof pressures[0]; ++n)
        failures += exercise_helper_continuation(opt, stack, pressures[n]);
    }
  for (unsigned opt = 0; opt <= 2; ++opt)
    for (int single = 0; single <= 1; ++single) failures += exercise_seam_width(opt, single);
  for (unsigned opt = 0; opt <= 2; ++opt)
    for (unsigned kind = 0; kind < 6; ++kind) failures += exercise_signature(kind, opt);
  for (int ordinary = 0; ordinary <= 1; ++ordinary)
    for (int enabled = 0; enabled <= 1; ++enabled)
      for (int helper_path = 0; helper_path <= 1; ++helper_path)
        failures += exercise(enabled, helper_path, ordinary ? 1 : 10000, ordinary);
  failures += exercise_reentry();
  return failures != 0;
#else
  puts("AArch64 burst scratch test: not applicable on this host");
  return 0;
#endif
}
