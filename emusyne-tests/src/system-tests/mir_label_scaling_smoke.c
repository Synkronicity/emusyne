#include "mir.h"
#include "mir-gen.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct allocation_stats { size_t calls, bytes, largest; };
static void note (struct allocation_stats *s, size_t size) {
  s->calls++;
  s->bytes += size;
  if (s->largest < size) s->largest = size;
}

static void *count_malloc (size_t size, void *arg) { note (arg, size); return malloc (size); }

static void *count_calloc (size_t n, size_t size, void *arg) {
  note (arg, n * size);
  return calloc (n, size);
}

static void *count_realloc (void *p, size_t old, size_t size, void *arg) {
  (void) old;
  note (arg, size);
  return realloc (p, size);
}

static void count_free (void *p, void *arg) { (void) arg; free (p); }
static void link_only (MIR_context_t ctx, MIR_item_t func) { (void) ctx; (void) func; }
static unsigned failures, checks, serial;
#define CHECK(COND) do { checks++; if (!(COND)) { failures++; \
  fprintf (stderr, "label scaling line%d: %s\n", __LINE__, #COND); } } while (0)

static MIR_module_t new_module (MIR_context_t ctx) {
  char name[64];
  snprintf (name, sizeof name, "labels_%u", serial++);
  return MIR_new_module (ctx, name);
}

/* One return avoids simplify's separate return-merging label. The adjacent
   labels, dead label, conditional and jump chain exercise canonicalization. */
static MIR_item_t branch_func (MIR_context_t ctx, const char *name) {
  MIR_type_t result = MIR_T_I64;
  MIR_item_t f = MIR_new_func (ctx, name, 1, &result, 1, MIR_T_I64, "x");
  MIR_reg_t x = MIR_reg (ctx, "x", f->u.func);
  MIR_reg_t r = MIR_new_func_reg (ctx, f->u.func, MIR_T_I64, "r");
  MIR_label_t zero = MIR_new_label (ctx), alias = MIR_new_label (ctx);
  MIR_label_t join = MIR_new_label (ctx), dead = MIR_new_label (ctx);
  MIR_append_insn (ctx, f, MIR_new_insn (ctx, MIR_BF, MIR_new_label_op (ctx, zero),
                                        MIR_new_reg_op (ctx, x)));
  MIR_append_insn (ctx, f, MIR_new_insn (ctx, MIR_MOV, MIR_new_reg_op (ctx, r),
                                        MIR_new_int_op (ctx, 17)));
  MIR_append_insn (ctx, f, MIR_new_insn (ctx, MIR_JMP, MIR_new_label_op (ctx, alias)));
  MIR_append_insn (ctx, f, zero);
  MIR_append_insn (ctx, f, MIR_new_insn (ctx, MIR_MOV, MIR_new_reg_op (ctx, r),
                                        MIR_new_int_op (ctx, 29)));
  MIR_append_insn (ctx, f, alias);
  MIR_append_insn (ctx, f, join);
  MIR_append_insn (ctx, f, MIR_new_ret_insn (ctx, 1, MIR_new_reg_op (ctx, r)));
  MIR_append_insn (ctx, f, dead);
  MIR_finish_func (ctx);
  return f;
}

static void check_branch (MIR_context_t ctx, MIR_item_t f) {
  // Generate before interpreting: MIR's interpreter retains an item->data
  // cache, whereas MIR_gen requires that scratch field to be clear on entry.
  MIR_set_gen_interface (ctx, f);
  int64_t (*native) (int64_t) = (int64_t (*) (int64_t)) f->addr;
  CHECK (native (0) == 29 && native (1) == 17);
  MIR_val_t arg, out;
  for (int64_t x = 0; x < 2; x++) {
    arg.i = x;
    MIR_interp_arr (ctx, f, &out, 1, &arg);
    CHECK (out.i == (x ? 17 : 29));
  }
  int64_t previous = -1;
  for (MIR_insn_t i = DLIST_HEAD (MIR_insn_t, f->u.func->insns); i;
       i = DLIST_NEXT (MIR_insn_t, i)) {
    if (i->code != MIR_LABEL) continue;
    CHECK (i->ops[0].u.i > previous);
    previous = i->ops[0].u.i;
  }
}

static struct allocation_stats probe (MIR_context_t ctx, struct allocation_stats *stats) {
  MIR_module_t m = new_module (ctx);
  MIR_item_t f = branch_func (ctx, "probe");
  MIR_finish_module (ctx);
  MIR_load_module (ctx, m);
  memset (stats, 0, sizeof *stats);
  MIR_link (ctx, link_only, NULL);
  struct allocation_stats result = *stats;
  check_branch (ctx, f);
  MIR_remove_module (ctx, m);
  return result;
}

static void unused_history (MIR_context_t ctx, size_t count) {
  MIR_module_t m = new_module (ctx);
  MIR_type_t result = MIR_T_I64;
  MIR_item_t f = MIR_new_func (ctx, "unused", 1, &result, 0);
  for (size_t n = 0; n < count; ++n) MIR_append_insn (ctx, f, MIR_new_label (ctx));
  MIR_append_insn (ctx, f, MIR_new_ret_insn (ctx, 1, MIR_new_int_op (ctx, 41)));
  MIR_finish_func (ctx);
  MIR_finish_module (ctx);
  MIR_load_module (ctx, m);
  MIR_link (ctx, link_only, NULL);
  CHECK (DLIST_HEAD (MIR_insn_t, f->u.func->insns)->code != MIR_LABEL);
  MIR_remove_module (ctx, m);
}

/* Truly used labels, not a huge chain of adjacent labels which simplification
   aliases down to one. The table is deliberately larger than later probes. */
static void used_history (MIR_context_t ctx, size_t count) {
  MIR_module_t m = new_module (ctx);
  MIR_type_t result = MIR_T_I64;
  MIR_item_t f = MIR_new_func (ctx, "used", 1, &result, 2, MIR_T_I64, "x", MIR_T_I64, "r");
  MIR_reg_t x = MIR_reg (ctx, "x", f->u.func), r = MIR_reg (ctx, "r", f->u.func);
  MIR_label_t done = MIR_new_label (ctx);
  MIR_label_t *labels = malloc (count * sizeof *labels);
  MIR_op_t *ops = malloc ((count + 1) * sizeof *ops);
  if (!labels || !ops) abort ();
  ops[0] = MIR_new_reg_op (ctx, x);
  for (size_t n = 0; n < count; ++n) {
    labels[n] = MIR_new_label (ctx);
    ops[n + 1] = MIR_new_label_op (ctx, labels[n]);
  }
  MIR_append_insn (ctx, f, MIR_new_insn_arr (ctx, MIR_SWITCH, count + 1, ops));
  for (size_t n = 0; n < count; ++n) {
    MIR_append_insn (ctx, f, labels[n]);
    MIR_append_insn (ctx, f, MIR_new_insn (ctx, MIR_ADD, MIR_new_reg_op (ctx, r),
        MIR_new_reg_op (ctx, r), MIR_new_int_op (ctx, n + 1)));
    MIR_append_insn (ctx, f, MIR_new_insn (ctx, MIR_JMP, MIR_new_label_op (ctx, done)));
  }
  MIR_append_insn (ctx, f, done);
  MIR_append_insn (ctx, f, MIR_new_ret_insn (ctx, 1, MIR_new_reg_op (ctx, r)));
  MIR_finish_func (ctx);
  MIR_finish_module (ctx);
  MIR_load_module (ctx, m);
  MIR_link (ctx, link_only, NULL);
  for (size_t n = 0; n < count; n += count / 4) {
    MIR_val_t args[2] = {{.i = n}, {.i = 100}}, out;
    MIR_interp_arr (ctx, f, &out, 2, args);
    CHECK (out.i == 101 + (int64_t) n);
  }
  free (ops);
  free (labels);
  MIR_remove_module (ctx, m);
}

static void label_address_and_inline (MIR_context_t ctx) {
  MIR_module_t m = new_module (ctx);
  MIR_type_t result = MIR_T_I64;
  MIR_item_t f = MIR_new_func (ctx, "addresses", 1, &result, 1, MIR_T_I64, "x");
  MIR_reg_t x = MIR_reg (ctx, "x", f->u.func);
  MIR_reg_t addr = MIR_new_func_reg (ctx, f->u.func, MIR_T_I64, "addr");
  MIR_label_t begin = MIR_new_label (ctx), target = MIR_new_label (ctx);
  MIR_append_insn (ctx, f, begin);
  MIR_append_insn (ctx, f, MIR_new_insn (ctx, MIR_LADDR, MIR_new_reg_op (ctx, addr),
                                        MIR_new_label_op (ctx, target)));
  MIR_append_insn (ctx, f, MIR_new_insn (ctx, MIR_JMPI, MIR_new_reg_op (ctx, addr)));
  MIR_append_insn (ctx, f, target);
  MIR_append_insn (ctx, f, MIR_new_ret_insn (ctx, 1, MIR_new_reg_op (ctx, x)));
  MIR_finish_func (ctx);
  MIR_item_t absolute = MIR_new_lref_data (ctx, "abs", target, NULL, 0);
  MIR_item_t difference = MIR_new_lref_data (ctx, "diff", target, begin, 7);
  MIR_item_t base = MIR_new_lref_data (ctx, "base", begin, NULL, 0);
  MIR_item_t callee = branch_func (ctx, "callee");
  MIR_item_t proto = MIR_new_proto (ctx, "callee_proto", 1, &result, 1, MIR_T_I64, "x");
  MIR_item_t caller = MIR_new_func (ctx, "caller", 1, &result, 1, MIR_T_I64, "x");
  MIR_reg_t input = MIR_reg (ctx, "x", caller->u.func);
  MIR_reg_t output = MIR_new_func_reg (ctx, caller->u.func, MIR_T_I64, "out");
  MIR_op_t call_ops[] = {MIR_new_ref_op (ctx, proto), MIR_new_ref_op (ctx, callee),
                        MIR_new_reg_op (ctx, output), MIR_new_reg_op (ctx, input)};
  MIR_append_insn (ctx, caller, MIR_new_insn_arr (ctx, MIR_INLINE, 4, call_ops));
  MIR_append_insn (ctx, caller, MIR_new_ret_insn (ctx, 1, MIR_new_reg_op (ctx, output)));
  MIR_finish_func (ctx);
  MIR_finish_module (ctx);
  MIR_load_module (ctx, m);
  // Several functions and an unrelated queued module share one link call.
  MIR_module_t m2 = new_module (ctx);
  MIR_item_t queued = branch_func (ctx, "queued");
  MIR_finish_module (ctx);
  MIR_load_module (ctx, m2);
  MIR_link (ctx, MIR_set_gen_interface, NULL);
  int64_t (*native) (int64_t) = (int64_t (*) (int64_t)) f->addr;
  CHECK (native (47) == 47);
  int64_t (*inlined) (int64_t) = (int64_t (*) (int64_t)) caller->addr;
  CHECK (inlined (0) == 29 && inlined (1) == 17);
  int64_t (*other) (int64_t) = (int64_t (*) (int64_t)) queued->addr;
  CHECK (other (0) == 29 && other (1) == 17);
  uintptr_t a, b;
  int64_t delta;
  memcpy (&a, absolute->addr, sizeof a);
  memcpy (&b, base->addr, sizeof b);
  memcpy (&delta, difference->addr, sizeof delta);
  CHECK (delta == (int64_t) (a - b) + 7);
  CHECK (a >= (uintptr_t) f->u.func->machine_code
         && a < (uintptr_t) f->u.func->machine_code + f->u.func->machine_code_len);
  MIR_remove_module (ctx, m2);
  MIR_remove_module (ctx, m);
}

int main (void) {
  struct allocation_stats stats = {0};
  struct MIR_alloc alloc = {count_malloc, count_calloc, count_realloc, count_free, &stats};
  MIR_context_t ctx = MIR_init2 (&alloc, NULL);
  MIR_gen_init (ctx);
  MIR_gen_set_optimize_level (ctx, 2);
  (void) probe (ctx, &stats); // warm up reusable compiler/interpreter arenas
  struct allocation_stats baseline = probe (ctx, &stats);
  unused_history (ctx, 300000);
  struct allocation_stats after = probe (ctx, &stats);
  fprintf (stderr, "tiny link allocation baseline=%zu/%zu after-history=%zu/%zu bytes/largest\n",
           baseline.bytes, baseline.largest, after.bytes, after.largest);
  // Structural regression, not a noisy elapsed-time assertion. The old
  // lifetime-indexed vector allocates hundreds of KB for this tiny function.
  CHECK (after.largest < 65536);
  CHECK (after.bytes <= baseline.bytes + 65536);
  used_history (ctx, 16384);
  clock_t begin = clock ();
  for (unsigned n = 0; n < 64; ++n) {
    after = probe (ctx, &stats);
    CHECK (after.largest < 65536);
  }
  fprintf (stderr, "64 tiny functions after used history: %.3f CPU ms (informational)\n",
           1000.0 * (clock () - begin) / CLOCKS_PER_SEC);
  label_address_and_inline (ctx);
  MIR_gen_finish (ctx);
  MIR_finish (ctx);
  fprintf (stderr, "MIR label scaling: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
