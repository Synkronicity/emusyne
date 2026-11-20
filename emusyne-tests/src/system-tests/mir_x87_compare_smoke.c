#include "mir.h"
#include "mir-gen.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; \
  if (failures < 12) fprintf(stderr, "FAIL line %u: %s\n", __LINE__, #x); } } while (0)

/* Both outputs are observable, including when the saved input is also the result
   destination. This catches destructive multi-instruction operand aliasing. */
static void test(unsigned opt, unsigned wide, unsigned preserving, unsigned alias,
                 unsigned interpreted, unsigned legacy) {
  MIR_context_t ctx = MIR_init();
  MIR_module_t mod = MIR_new_module(ctx, "compare");
  MIR_type_t ret = MIR_T_I64, fp = wide ? MIR_T_D : MIR_T_F;
  MIR_item_t f = MIR_new_func(ctx, "compare", 1, &ret, 3,
      fp, "a", fp, "b", MIR_T_I64, "saved");
  MIR_reg_t a = MIR_reg(ctx, "a", f->u.func), b = MIR_reg(ctx, "b", f->u.func);
  MIR_reg_t saved = MIR_reg(ctx, "saved", f->u.func);
  MIR_reg_t result = alias ? saved : MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "result");
  MIR_reg_t token = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "token");
  MIR_reg_t observed = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "observed");
#define R(r) MIR_new_reg_op(ctx, r)
  MIR_insn_code_t code = preserving
      ? (wide ? MIR_DCMPX87PSTATE : MIR_FCMPX87PSTATE)
      : (wide ? MIR_DCMPX87 : MIR_FCMPX87);
  if (legacy == 1) code = wide ? MIR_DEQPSTATE : MIR_FEQPSTATE;
  if (legacy == 2) code = wide ? MIR_DLTPSTATE : MIR_FLTPSTATE;
  MIR_insn_t cmp = preserving
      ? MIR_new_insn(ctx, code, R(result), R(token), R(a), R(b), R(saved))
      : MIR_new_insn(ctx, code, R(result), R(a), R(b));
  CHECK(MIR_insn_nops(ctx, cmp) == (preserving ? 5u : 3u));
  MIR_append_insn(ctx, f, cmp);
  if (preserving) {
    MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_PSTATE_GET, R(observed), R(token)));
    MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_OR, R(result), R(result), R(observed)));
  }
  MIR_append_insn(ctx, f, MIR_new_ret_insn(ctx, 1, R(result)));
  MIR_finish_func(ctx); MIR_finish_module(ctx); MIR_load_module(ctx, mod);
  if (interpreted) MIR_link(ctx, MIR_set_interp_interface, NULL);
  else {
    MIR_gen_init(ctx); MIR_gen_set_optimize_level(ctx, opt);
    MIR_link(ctx, MIR_set_gen_interface, NULL);
    MIR_gen(ctx, f);
    unsigned comparisons = 0;
    for (size_t off = 0; off + 4 <= f->u.func->machine_code_len; off += 4) {
      uint32_t word;
      memcpy(&word, (char *)f->u.func->machine_code + off, 4);
      comparisons += (word & 0xffa0fc1fu) == 0x1e202010u;
    }
    CHECK(comparisons == 1);
  }
  const double values[] = {-INFINITY, -3.0, -0.0, 0.0, 2.0, INFINITY, NAN};
  for (unsigned i = 0; i < sizeof(values)/sizeof(*values); ++i)
    for (unsigned j = 0; j < sizeof(values)/sizeof(*values); ++j)
      for (unsigned flags = 0; flags < 16; ++flags) {
        const double x = values[i], y = values[j];
        const uint64_t saved_flags = (uint64_t)flags << 28;
        const uint64_t comparison = legacy == 1 ? x == y : legacy == 2 ? x < y
                                                : x == y ? 0x40 : x < y ? 1 : 0;
        const uint64_t expected = comparison | (preserving ? saved_flags : 0);
        uint64_t actual;
        if (interpreted) {
          MIR_val_t args[3], answer;
          if (wide) { args[0].d = x; args[1].d = y; }
          else { args[0].f = (float)x; args[1].f = (float)y; }
          args[2].u = saved_flags;
          MIR_interp_arr(ctx, f, &answer, 3, args);
          actual = answer.u;
        } else if (wide) {
          actual = ((uint64_t (*)(double, double, uint64_t))f->addr)(x, y, saved_flags);
        } else {
          actual = ((uint64_t (*)(float, float, uint64_t))f->addr)((float)x, (float)y, saved_flags);
        }
        if (actual != expected && failures < 12)
          fprintf(stderr, "opt%u wide%u preserve%u alias%u interp%u legacy%u x%g y%g flags%x actual%llx expected%llx\n",
                  opt, wide, preserving, alias, interpreted, legacy, x, y, flags,
                  (unsigned long long)actual, (unsigned long long)expected);
        CHECK(actual == expected);
      }
  if (!interpreted) MIR_gen_finish(ctx);
  MIR_finish(ctx);
#undef R
}

int main(void) {
  for (unsigned interpreted = 0; interpreted <= 1; ++interpreted) {
#if !defined(__aarch64__)
    if (!interpreted) continue;
#endif
    for (unsigned opt = 0; opt <= (interpreted ? 0u : 2u); ++opt)
      for (unsigned wide = 0; wide <= 1; ++wide) {
        test(opt, wide, 0, 0, interpreted, 0);
        test(opt, wide, 1, 0, interpreted, 0);
        test(opt, wide, 1, 1, interpreted, 0);
        /* Existing five-operand descriptor and destructive-alias regressions. */
        for (unsigned legacy = 1; legacy <= 2; ++legacy)
          for (unsigned alias = 0; alias <= 1; ++alias)
            test(opt, wide, 1, alias, interpreted, legacy);
      }
  }
  printf("x87 comparison: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
