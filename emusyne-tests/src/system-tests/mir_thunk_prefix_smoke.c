#include "mir.h"
#include "mir-gen.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t target_a (void) { return UINT64_C (0x1122334455667788); }
static uint64_t target_b (void) { return UINT64_C (0x8877665544332211); }

static int fail (const char *what) {
  fprintf (stderr, "MIR thunk-prefix smoke failed: %s\n", what);
  return 1;
}

static int exercise_layout (size_t prefix_size, size_t alignment, size_t count) {
  MIR_context_t ctx = MIR_init ();
  void *first = NULL, *last = NULL;
  uint8_t first_prefix[16];
  MIR_set_thunk_prefix (ctx, prefix_size, alignment);
  if (MIR_get_thunk_prefix_size (ctx) != prefix_size) return fail ("reported prefix size");
  for (size_t i = 0; i < count; i++) {
    void *entry = _MIR_get_thunk (ctx);
    uint8_t expected[16], replacement[16];
    uint8_t *prefix;
    uint64_t (*fn) (void);
    if (entry == NULL) return fail ("thunk allocation");
    if (((uintptr_t) entry & (alignment - 1)) != 0) return fail ("entry alignment");
    prefix = MIR_get_thunk_prefix (ctx, entry);
    if (prefix != (uint8_t *) entry - prefix_size) return fail ("prefix adjacency");
    if (prefix_size != 0) {
      if (prefix_size > sizeof (expected)) return fail ("test prefix capacity");
      memset (expected, 0, prefix_size);
      if (memcmp (prefix, expected, prefix_size) != 0) return fail ("initial zero fill");
      for (size_t n = 0; n < prefix_size; n++) replacement[n] = (uint8_t) (i + n + 1);
      MIR_update_thunk_prefix (ctx, entry, 0, replacement, prefix_size);
      if (memcmp (prefix, replacement, prefix_size) != 0) return fail ("mutable update");
      replacement[prefix_size - 1] ^= UINT8_C (0x5a);
      MIR_update_thunk_prefix (ctx, entry, prefix_size - 1, replacement + prefix_size - 1, 1);
      if (prefix[prefix_size - 1] != replacement[prefix_size - 1])
        return fail ("bounded partial update");
      if (i == 0) memcpy (first_prefix, prefix, prefix_size);
    }
    {
      uintptr_t forced_far = ((uintptr_t) entry + (UINT64_C (1) << 40)) & ~(uintptr_t) 3;
      _MIR_redirect_thunk (ctx, entry, (void *) forced_far);
      if (_MIR_get_thunk_addr (ctx, entry) != (void *) forced_far)
        return fail ("forced-far redirect decode");
    }
    _MIR_redirect_thunk (ctx, entry, (void *) target_a);
    if (_MIR_get_thunk_addr (ctx, entry) != (void *) target_a) return fail ("redirect decode");
    if (prefix_size != 0 && memcmp (prefix, replacement, prefix_size) != 0)
      return fail ("redirect corrupted prefix");
    fn = (uint64_t (*) (void)) entry;
    if (fn () != target_a ()) return fail ("far redirect execution");
    if (first == NULL) first = entry;
    last = entry;
  }
  if (count > 1) {
    uint64_t (*fn) (void);
    _MIR_redirect_thunk (ctx, last, first);
    if (_MIR_get_thunk_addr (ctx, last) != first) return fail ("near redirect decode");
    fn = (uint64_t (*) (void)) last;
    if (fn () != target_a ()) return fail ("near redirect execution");
    _MIR_redirect_thunk (ctx, first, (void *) target_b);
    if (fn () != target_b ()) return fail ("redirect remains mutable");
  }
  if (prefix_size != 0
      && memcmp (MIR_get_thunk_prefix (ctx, first), first_prefix, prefix_size) != 0)
    return fail ("holder rollover corrupted earlier prefix");
  MIR_finish (ctx);
  return 0;
}

static int exercise_generated_lifetime (void) {
  MIR_context_t ctx = MIR_init ();
  MIR_module_t module;
  MIR_item_t func;
  MIR_type_t result_type = MIR_T_I64;
  MIR_reg_t result;
  uint8_t header[16], replacement[16];
  uint64_t (*entry) (void);

  MIR_set_thunk_prefix (ctx, sizeof (header), 16);
  module = MIR_new_module (ctx, "thunk_prefix_lifetime");
  func = MIR_new_func (ctx, "answer", 1, &result_type, 0);
  result = MIR_new_func_reg (ctx, func->u.func, MIR_T_I64, "result");
  MIR_append_insn (ctx, func,
                   MIR_new_insn (ctx, MIR_MOV, MIR_new_reg_op (ctx, result),
                                 MIR_new_int_op (ctx, 42)));
  MIR_append_insn (ctx, func, MIR_new_ret_insn (ctx, 1, MIR_new_reg_op (ctx, result)));
  MIR_finish_func (ctx);
  MIR_finish_module (ctx);
  MIR_load_module (ctx, module);
  MIR_gen_init (ctx);
  MIR_link (ctx, MIR_set_gen_interface, NULL);
  entry = (uint64_t (*) (void)) func->addr;
  if (entry == NULL || entry () != 42) return fail ("generated prefixed thunk execution");
  for (size_t n = 0; n < sizeof (header); n++) header[n] = (uint8_t) (0xa0 + n);
  MIR_update_thunk_prefix (ctx, (void *) entry, 0, header, sizeof (header));
  if (memcmp (MIR_get_thunk_prefix (ctx, (void *) entry), header, sizeof (header)) != 0)
    return fail ("generated prefix update");
  MIR_remove_module (ctx, module);
  for (size_t n = 0; n < sizeof (replacement); n++) replacement[n] = (uint8_t) (0x50 + n);
  MIR_update_thunk_prefix (ctx, (void *) entry, 0, replacement, sizeof (replacement));
  if (memcmp (MIR_get_thunk_prefix (ctx, (void *) entry), replacement, sizeof (replacement)) != 0
      || entry () != 42)
    return fail ("prefix lifetime after module removal");
  MIR_gen_finish (ctx);
  MIR_finish (ctx);
  return 0;
}

static int exercise_nzcv_branch_relocation (void) {
#if defined(__aarch64__)
  MIR_context_t ctx = MIR_init ();
  MIR_module_t module = MIR_new_module (ctx, "nzcv_branch_relocation");
  MIR_type_t result_type = MIR_T_I64;
  MIR_item_t func = MIR_new_func (ctx, "nzcv_branch", 1, &result_type, 2,
                                  MIR_T_I64, "flags", MIR_T_I64, "cold");
  MIR_reg_t flags = MIR_reg (ctx, "flags", func->u.func);
  MIR_reg_t cold = MIR_reg (ctx, "cold", func->u.func);
  MIR_reg_t result = MIR_new_func_reg (ctx, func->u.func, MIR_T_I64, "result");
  MIR_insn_t taken = MIR_new_label (ctx);
  MIR_insn_t fall = MIR_new_label (ctx);
  MIR_insn_t cold_path = MIR_new_label (ctx);
  uint64_t (*entry) (uint64_t, uint64_t);

  /* Put the dynamic NZCV branch in a cold BB after the first return and point it backward.  The
     lazy AArch64 BB relocator must preserve TBZ's bit-number field while patching its imm14. */
  MIR_append_insn (ctx, func,
                   MIR_new_insn (ctx, MIR_BT, MIR_new_label_op (ctx, cold_path),
                                 MIR_new_reg_op (ctx, cold)));
  MIR_append_insn (ctx, func, taken);
  MIR_append_insn (ctx, func,
                   MIR_new_insn (ctx, MIR_MOV, MIR_new_reg_op (ctx, result),
                                 MIR_new_int_op (ctx, 1)));
  MIR_append_insn (ctx, func, MIR_new_ret_insn (ctx, 1, MIR_new_reg_op (ctx, result)));
  MIR_append_insn (ctx, func, fall);
  MIR_append_insn (ctx, func,
                   MIR_new_insn (ctx, MIR_MOV, MIR_new_reg_op (ctx, result),
                                 MIR_new_int_op (ctx, 0)));
  MIR_append_insn (ctx, func, MIR_new_ret_insn (ctx, 1, MIR_new_reg_op (ctx, result)));
  MIR_append_insn (ctx, func, cold_path);
  MIR_append_insn (ctx, func,
                   MIR_new_insn (ctx, MIR_NZCV_BNE, MIR_new_label_op (ctx, taken),
                                 MIR_new_reg_op (ctx, flags)));
  MIR_append_insn (ctx, func,
                   MIR_new_insn (ctx, MIR_JMP, MIR_new_label_op (ctx, fall)));
  MIR_finish_func (ctx);
  MIR_finish_module (ctx);
  MIR_load_module (ctx, module);
  MIR_gen_init (ctx);
  MIR_gen_set_optimize_level (ctx, 2);
  MIR_link (ctx, MIR_set_gen_interface, NULL);
  entry = (uint64_t (*) (uint64_t, uint64_t)) func->addr;
  const uint64_t z_result = entry ? entry (UINT64_C (1) << 30, 1) : UINT64_MAX;
  const uint64_t nz_result = entry ? entry (0, 1) : UINT64_MAX;
  if (entry == NULL || z_result != 0 || nz_result != 1) {
    fprintf (stderr, "NZCV relocation results: z=%" PRIu64 " nz=%" PRIu64 "\n",
             z_result, nz_result);
    MIR_gen_finish (ctx);
    MIR_finish (ctx);
    return fail ("NZCV TBZ backward relocation");
  }
  MIR_gen_finish (ctx);
  MIR_finish (ctx);
#endif
  return 0;
}

int main (void) {
  /* The large case necessarily crosses multiple host code holders on both 4K and 16K hosts. */
  if (exercise_layout (0, 16, 2) != 0 || exercise_layout (8, 16, 2) != 0
      || exercise_layout (16, 32, 2048) != 0 || exercise_generated_lifetime () != 0
      || exercise_nzcv_branch_relocation () != 0)
    return 1;
  fprintf (stderr,
           "MIR mutable thunk-prefix layout, redirects, and NZCV relocation passed\n");
  return 0;
}
